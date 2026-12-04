#include "Halide.h"

#include <map>
#include <stdio.h>

namespace {

using std::vector;

using namespace Halide;
using namespace Halide::Internal;

template<typename T>
Expr wild() {
    return Variable::make(halide_type_of<T>(), "*");
}

class CollectPrefetches : public IRVisitor {
private:
    using IRVisitor::visit;

    void visit(const Call *op) override {
        if (op->is_intrinsic(Call::prefetch)) {
            prefetches.push_back(op->args);
        }
    }

public:
    vector<vector<Expr>> prefetches;
};

bool check(const vector<vector<Expr>> &expected, vector<vector<Expr>> &result) {
    if (result.size() != expected.size()) {
        std::cout << "Expect " << expected.size() << " prefetches instead of "
                  << result.size() << "\n";
        return false;
    }
    for (size_t i = 0; i < expected.size(); ++i) {
        if (expected[i].size() != result[i].size()) {
            std::cout << "Expect prefetch args of size " << expected[i].size()
                      << ", got " << result[i].size() << " instead\n";
            return false;
        }
        for (size_t j = 0; j < expected[i].size(); ++j) {
            const Variable *var = expected[i][j].as<Variable>();
            bool is_wild = var && var->name == "*";
            if (!is_wild && !equal(expected[i][j], result[i][j])) {
                std::cout << "Expect \"" << expected[i][j] << "\" at arg index "
                          << j << ", got \"" << result[i][j] << "\" instead\n";
                return false;
            }
        }
    }
    return true;
}

Expr get_max_byte_size(const Target &t) {
    // See \ref reduce_prefetch_dimension for max_byte_size
    Expr max_byte_size;
    if (t.arch == Target::Hexagon) {
        max_byte_size = Expr();
    } else if (t.arch == Target::ARM && t.bits == 64 &&
               (t.os == Target::MacOS || t.os == Target::IOS)) {
        max_byte_size = 128;
    } else if (t.arch == Target::ARM && t.bits == 64) {
        max_byte_size = 64;
    } else if (t.arch == Target::ARM) {
        max_byte_size = 32;
    } else {
        max_byte_size = 64;
    }
    return max_byte_size;
}

Expr get_stride(const Target &t, const Expr &elem_byte_size) {
    Expr max_byte_size = get_max_byte_size(t);
    return max_byte_size.defined() ? simplify(max_byte_size / elem_byte_size) : 1;
}

int test1(const Target &t) {
    Func f("f"), g("g");
    Var x("x");

    f(x) = x;
    g(x) = f(0);

    f.compute_root();
    g.prefetch(f, x, x, 8);

    Module m = g.compile_to_module({}, "", t);
    CollectPrefetches collect;
    m.functions()[0].body.accept(&collect);

    vector<vector<Expr>> expected = {{Variable::make(Handle(), f.name()), 0, 1, get_stride(t, 4)}};
    if (!check(expected, collect.prefetches)) {
        return 1;
    }
    return 0;
}

int test2(const Target &t) {
    Param<bool> p;

    Func f("f"), g("g");
    Var x("x");

    f(x) = x;
    g(x) = f(0);

    f.compute_root();
    g.specialize(p).prefetch(f, x, x, 8);
    g.specialize_fail("No prefetch");

    Module m = g.compile_to_module({p}, "", t);
    CollectPrefetches collect;
    m.functions()[0].body.accept(&collect);

    vector<vector<Expr>> expected = {{Variable::make(Handle(), f.name()), 0, 1, get_stride(t, 4)}};
    if (!check(expected, collect.prefetches)) {
        return 1;
    }
    return 0;
}

int test3(const Target &t) {
    Func f("f"), g("g"), h("h");
    Var x("x"), xo("xo");

    f(x) = x;
    h(x) = f(x) + 1;
    g(x) = h(0);

    f.compute_root();
    g.split(x, xo, x, 32);
    h.compute_at(g, xo);
    g.prefetch(f, xo, xo, 1);

    Module m = g.compile_to_module({}, "", t);
    CollectPrefetches collect;
    m.functions()[0].body.accept(&collect);

    vector<vector<Expr>> expected = {{Variable::make(Handle(), f.name()), 0, 1, get_stride(t, 4)}};
    if (!check(expected, collect.prefetches)) {
        return 1;
    }
    return 0;
}

int test4(const Target &t) {
    Func f("f"), g("g"), h("h");
    Var x("x");

    f(x) = x;
    h(x) = f(x) + 1;
    g(x) = h(0);

    f.compute_root();
    h.compute_root();
    g.prefetch(f, x, x, 1);

    Module m = g.compile_to_module({}, "", t);
    CollectPrefetches collect;
    m.functions()[0].body.accept(&collect);

    // There shouldn't be any prefetches since there is no call to 'f'
    // within the loop nest of 'g'
    vector<vector<Expr>> expected = {};
    if (!check(expected, collect.prefetches)) {
        return 1;
    }
    return 0;
}

int test5(const Target &t) {
    Func f("f"), g("g");
    Var x("x"), y("y");

    f(x, y) = x + y;
    g(x, y) = f(0, 0);

    f.compute_root();
    g.prefetch(f, x, y, 8);

    Module m = g.compile_to_module({}, "", t);
    CollectPrefetches collect;
    m.functions()[0].body.accept(&collect);

    vector<vector<Expr>> expected = {{Variable::make(Handle(), f.name()), 0, 1, get_stride(t, 4)}};
    if (!check(expected, collect.prefetches)) {
        return 1;
    }
    return 0;
}

int test6(const Target &t) {
    Param<bool> p;

    Func f("f"), g("g");
    Var x("x"), y("y");

    f(x, y) = x + y;
    g(x, y) = f(0, 0);

    f.compute_root();
    g.specialize(p).prefetch(f, x, y, 8);
    g.specialize_fail("No prefetch");

    Module m = g.compile_to_module({p}, "", t);
    CollectPrefetches collect;
    m.functions()[0].body.accept(&collect);

    vector<vector<Expr>> expected = {{Variable::make(Handle(), f.name()), 0, 1, get_stride(t, 4)}};
    if (!check(expected, collect.prefetches)) {
        return 1;
    }
    return 0;
}

int test7(const Target &t) {
    Func f("f"), g("g"), h("h");
    Var x("x"), xo("xo"), y("y");

    f(x, y) = x + y;
    h(x, y) = f(x, y) + 1;
    g(x, y) = h(0, 0);

    f.compute_root();
    g.split(x, xo, x, 32);
    h.compute_at(g, xo);
    g.prefetch(f, xo, y, 1);

    Module m = g.compile_to_module({}, "", t);
    CollectPrefetches collect;
    m.functions()[0].body.accept(&collect);

    vector<vector<Expr>> expected = {{Variable::make(Handle(), f.name()), 0, 1, get_stride(t, 4)}};
    if (!check(expected, collect.prefetches)) {
        return 1;
    }
    return 0;
}

int test8(const Target &t) {
    Func f("f"), g("g"), h("h");
    Var x("x"), y("y");

    f(x, y) = x + y;
    h(x, y) = f(x, y) + 1;
    g(x, y) = h(0, 0);

    f.compute_root();
    h.compute_root();
    g.prefetch(f, x, y, 1);

    Module m = g.compile_to_module({}, "", t);
    CollectPrefetches collect;
    m.functions()[0].body.accept(&collect);

    // There shouldn't be any prefetches since there is no call to 'f'
    // within the loop nest of 'g'
    vector<vector<Expr>> expected = {};
    if (!check(expected, collect.prefetches)) {
        return 1;
    }
    return 0;
}

int test9(const Target &t) {
    Func f("f"), g("g");
    Var x("x"), y("y"), xo("xo"), yo("yo"), xi("xi"), yi("yi");

    f(x, y) = x + y;
    f.compute_root();

    g(x, y) = f(x, y);
    g.tile(x, y, xo, yo, xi, yi, 8, 4, TailStrategy::RoundUp)
        .vectorize(xi)
        .unroll(yi);

    f.in()
        .compute_at(g, xo)
        .vectorize(x)
        .unroll(y)
        .prefetch(f, x, y, 123, PrefetchBoundStrategy::NonFaulting);

    Module m = g.compile_to_module({}, "", t);
    CollectPrefetches collect;
    m.functions()[0].body.accept(&collect);

    vector<vector<Expr>> expected;
    for (int i = 0; i < 4; i++) {
        Expr base = Variable::make(Handle(), f.name());
        // The offset arg is a variable that is ticklish to get right, so just use a wildcard for matching
        Expr offset = wild<int>();
        Expr extent0 = 1;
        Expr stride0 = get_stride(t, 4);
        if (t.arch == Target::Hexagon) {
            Expr extent1 = 1;
            Expr stride1 = wild<int>();
            expected.push_back({base, offset, extent0, stride0, extent1, stride1});
        } else {
            expected.push_back({base, offset, extent0, stride0});
        }
    }
    if (!check(expected, collect.prefetches)) {
        return 1;
    }
    return 0;
}

int test10(const Target &t) {
    Func f("f"), g("g");
    Var x("x"), y("y"), xo("xo"), yo("yo"), xi("xi"), yi("yi");

    f(x, y) = x + y;
    f.compute_root();

    g(x, y) = f(x, y);
    g.tile(x, y, xo, yo, xi, yi, 8, 4, TailStrategy::RoundUp)
        .vectorize(xi)
        .unroll(yi);

    f.in()
        .compute_at(g, xo)
        .split(x, xo, xi, 4)
        .vectorize(xi)
        .unroll(xo)
        .reorder(xi, y, xo)
        .unroll(y)
        // 123/4 because it's supposed to be equivalent to prefetching 123 elements ahead in the x direction.
        // Because this is the xo loop, the correct amount is 123/4.
        .prefetch(f, y, xo, 123 / 4, PrefetchBoundStrategy::NonFaulting);

    Module m = g.compile_to_module({}, "", t);
    CollectPrefetches collect;
    m.functions()[0].body.accept(&collect);

    vector<vector<Expr>> expected;
    for (int i = 0; i < 8; i++) {
        Expr base = Variable::make(Handle(), f.name());
        // The offset arg is a variable that is ticklish to get right, so just use a wildcard for matching
        Expr offset = wild<int>();
        if (t.arch == Target::Hexagon) {
            Expr extent0 = 4;
            Expr stride0 = get_stride(t, 4);
            Expr extent1 = 1;
            Expr stride1 = wild<int>();
            expected.push_back({base, offset, extent0, stride0, extent1, stride1});
        } else {
            Expr extent0 = 1;
            Expr stride0 = get_stride(t, 4);
            expected.push_back({base, offset, extent0, stride0});
        }
    }
    if (!check(expected, collect.prefetches)) {
        return 1;
    }
    return 0;
}

int test11(const Target &t) {
    Func f("f"), g("g");
    Var x("x"), y("y"), xo("xo"), yo("yo"), xi("xi"), yi("yi");

    f(x, y) = x + y;
    f.compute_root();

    g(x, y) = f(x, y);
    g.tile(x, y, xo, yo, xi, yi, 8, 4, TailStrategy::RoundUp)
        .vectorize(xi)
        .unroll(yi);

    f.in()
        .compute_at(g, xo)
        .split(x, xo, xi, 4, TailStrategy::RoundUp)
        .vectorize(xi)
        .unroll(xo)
        .reorder(xi, xo, y)
        .unroll(y)
        // 123/4 because it's supposed to be equivalent to prefetching 123 elements ahead in the x direction.
        // Because this is the xo loop, the correct amount is 123/4.
        .prefetch(f, xo, xo, 123 / 4, PrefetchBoundStrategy::NonFaulting);

    Module m = g.compile_to_module({}, "", t);
    CollectPrefetches collect;
    m.functions()[0].body.accept(&collect);

    vector<vector<Expr>> expected;
    for (int i = 0; i < 8; i++) {
        Expr base = Variable::make(Handle(), f.name());
        // The offset arg is a variable that is ticklish to get right, so just use a wildcard for matching
        Expr offset = wild<int>();
        if (t.arch == Target::Hexagon) {
            Expr extent0 = 4;
            Expr stride0 = get_stride(t, 4);
            Expr extent1 = 1;
            Expr stride1 = wild<int>();
            expected.push_back({base, offset, extent0, stride0, extent1, stride1});
        } else {
            Expr extent0 = 1;
            Expr stride0 = get_stride(t, 4);
            expected.push_back({base, offset, extent0, stride0});
        }
    }
    if (!check(expected, collect.prefetches)) {
        return 1;
    }
    return 0;
}

int test12(const Target &t) {
    Func f("f"), g("g"), h("h");
    Var x("x"), y("y"), c("c"), b("b");
    Var ci("ci"), co("co"), xo("xo");

    f(c, x, y, b) = c + x + y + b;

    RDom r(0, 4, 0, 1, 0, 16, "rdom");
    g(c, x, y, b) = 0;
    g(c, x, y, b) += f(r.z, x + r.x, y * 16 + r.y, b);

    h(c, x, y, b) = cast<uint8_t>(g(c, x, y, b));

    f.compute_root();

    g.compute_at(h, co)
        .store_in(MemoryType::Stack)
        .reorder(x, c)
        .vectorize(c, 16, TailStrategy::RoundUp);

    // This schedule is deliberately constructed to unroll a loop with prefetches
    // (so that hoist_prefetches() is tested).
    RVar rco, rci;
    g.update()
        .split(r.z, rco, rci, 16)
        .reorder(rci, c, x, rco, r.x, r.y)
        .vectorize(c, 4, TailStrategy::RoundUp)
        .unroll(c, 4, TailStrategy::RoundUp)
        .atomic()
        .vectorize(rci, 4)
        .unroll(rci)
        .unroll(x)
        .prefetch(f, c, rco, /*offset*/ 1, PrefetchBoundStrategy::NonFaulting);

    h.split(c, co, c, 16, TailStrategy::RoundUp)
        .split(x, xo, x, 4, TailStrategy::RoundUp)
        .reorder(x, c, co, xo, y, b)
        .vectorize(c);

    Module m = h.compile_to_module({}, "", t);
    CollectPrefetches collect;
    m.functions()[0].body.accept(&collect);

    vector<vector<Expr>> expected;
    for (int i = 0; i < 4; i++) {
        Expr base = Variable::make(Handle(), f.name());
        // The offset arg is a variable that is ticklish to get right, so just use a wildcard for matching
        Expr offset = wild<int>();
        if (t.arch == Target::Hexagon) {
            Expr extent0 = 16;
            Expr stride0 = get_stride(t, 4);
            Expr extent1 = 1;
            Expr stride1 = wild<int>();
            expected.push_back({base, offset, extent0, stride0, extent1, stride1});
        } else {
            Expr extent0 = 1;
            Expr stride0 = get_stride(t, 4);
            expected.push_back({base, offset, extent0, stride0});
        }
    }
    if (!check(expected, collect.prefetches)) {
        return 1;
    }
    return 0;
}

int test13(const Target &t) {
    // A prefetch of a struct-typed buffer prefetches its records' bytes.
    Type record = Type::Struct({{"d", Float(16)}, {"qs", Int(8), 32}});
    ImageParam in(record, 2, "in");
    Func f("f");
    Var x("x"), y("y");
    RDom r(0, 32);

    f(x, y) = 0;
    f(x, y) += cast<int>(field(in(x, y), "qs")[r]);
    f.update().prefetch(in, y, y, 1, PrefetchBoundStrategy::NonFaulting);

    Module m = f.compile_to_module({in}, "", t);
    CollectPrefetches collect;
    m.functions()[0].body.accept(&collect);

    vector<vector<Expr>> expected;
    if (t.arch != Target::Hexagon) {
        expected.push_back({Variable::make(Handle(), in.name()), wild<int>(), 1, get_stride(t, 1)});
    } else {
        // The records' bytes, contiguous within the row.
        expected.push_back({Variable::make(Handle(), in.name()), wild<int>(), wild<int>(), 1, 1, wild<int>()});
    }
    if (!check(expected, collect.prefetches)) {
        return 1;
    }
    return 0;
}

// The extents of the prefetches' row loops, with the lets between the
// prefetch and the loop whose name ends in 'outer' substituted.
class CollectPrefetchRows : public IRVisitor {
    using IRVisitor::visit;
    const std::string outer;
    vector<const LetStmt *> lets;
    bool inside = false;

    void visit(const LetStmt *op) override {
        if (inside) {
            lets.push_back(op);
        }
        IRVisitor::visit(op);
        if (inside) {
            lets.pop_back();
        }
    }

    void visit(const For *op) override {
        if (ends_with(op->name, outer)) {
            loop = op->name;
            inside = true;
            IRVisitor::visit(op);
            inside = false;
            return;
        }
        if (inside && starts_with(op->name, "prefetch_reduce_")) {
            Expr e = op->max - op->min + 1;
            for (auto it = lets.rbegin(); it != lets.rend(); ++it) {
                e = substitute((*it)->name, (*it)->value, e);
            }
            extents.push_back(e);
        }
        IRVisitor::visit(op);
    }

public:
    vector<Expr> extents;
    std::string loop;
    CollectPrefetchRows(const std::string &outer)
        : outer(outer) {
    }
};

int test14(const Target &t) {
    // Lets that depend on the prefetch's loop, between the loop and the
    // prefetch (here bounds inference's, of g's realization in a tail-guarded
    // tile), must be evaluated at the prefetched iteration, too.
    ImageParam in(Int(32), 2, "in");
    Func f("f"), g("g");
    Var x("x"), y("y"), yo("yo"), yi("yi");
    RDom r(0, 3);

    g(x, y) = in(x, y) * 2;
    f(x, y) = 0;
    f(x, y) += g(x, y + r);
    f.update().split(y, yo, yi, 4, TailStrategy::GuardWithIf);
    g.compute_at(f, yo);
    f.update().prefetch(in, yo, yo, 1, PrefetchBoundStrategy::NonFaulting);

    if (t.arch == Target::Hexagon) {
        // HVX prefetches 2D boxes: no row loops to check.
        return 0;
    }

    Module m = f.compile_to_module({in}, "", t);
    CollectPrefetchRows collect(".s1.y.yo");
    m.functions()[0].body.accept(&collect);

    // A tile of 4 rows of f reads 6 rows of g (and of in): within f's rows,
    // the next tile's 6 rows are prefetched.
    if (collect.extents.empty()) {
        std::cout << "Expected a loop over the prefetched rows\n";
        return 1;
    }
    // Evaluate at the first tile of 100 rows.
    std::map<std::string, Expr> at = {{collect.loop, 0}};
    visit_with(collect.extents[0].get(), [&](auto *self, const Variable *op) {
        if (ends_with(op->name, ".extent.1")) {
            at[op->name] = 100;
        } else if (ends_with(op->name, ".min.1")) {
            at[op->name] = 0;
        }
    });
    Expr rows = simplify(substitute(at, collect.extents[0]));
    if (!is_const(rows, 6)) {
        std::cout << "Expected 6 prefetched rows, got " << rows << " (" << collect.extents[0] << ")\n";
        return 1;
    }
    return 0;
}

int test_host_hvx() {
    ImageParam input(Int(32), 2, "input");
    Func f("f");
    Var x("x"), y("y");
    f(x, y) = input(x, y) * 2;
    f.prefetch(input, y, y, 2);

    // In #9496 the host LLVM backend rejected this prefetch during code generation.
    const Target t("host-hvx");
    f.compile_to_module({input}, "", t).compile_to_buffer();

    // Offload the producer and prefetch its result in a host consumer.
    Func g("g");
    g(x, y) = f(x, y) + 1;
    f.compute_root().hexagon();
    g.prefetch(f, y, y, 2);
    Module m = g.compile_to_module({input}, "", t);

    CollectPrefetches host, hexagon;
    m.functions().front().body.accept(&host);
    for (const Module &submodule : m.submodules()) {
        if (submodule.target().arch == Target::Hexagon) {
            for (const auto &func : submodule.functions()) {
                func.body.accept(&hexagon);
            }
        }
    }
    if (!check({{Variable::make(Handle(), f.name()), wild<int>(), 1, get_stride(t, 4)}}, host.prefetches) ||
        !check({{Variable::make(Handle(), input.name()), wild<int>(), wild<int>(), 1, 1, wild<int>()}}, hexagon.prefetches)) {
        return 1;
    }
    if (Target("hexagon-32-noos-hvx").supported()) {
        m.resolve_submodules().compile_to_buffer();
    }
    return 0;
}

}  // anonymous namespace

int main(int argc, char **argv) {
    // These schedules have no .hexagon() loops. Only the native Hexagon target
    // should produce range prefetches, even when the host target enables HVX.
    std::vector<Target> targets = {
        get_jit_target_from_environment(),
        Target("x86-64-linux"),
        Target("arm-32-linux"),
        Target("arm-64-linux"),
        Target("arm-64-macos"),
        Target("arm-64-ios"),
        Target("hexagon-32-noos-hvx"),
    };

    using Fn = int (*)(const Target &t);
    std::vector<Fn> tests = {test1, test2, test3, test4, test5, test6, test7, test8, test9, test10, test11, test12, test13, test14};

    for (const Target &t : targets) {
        std::cout << "Testing target: " << t << "\n";
        for (size_t i = 0; i < tests.size(); i++) {
            printf("Running prefetch test %d\n", (int)i + 1);
            int result = tests[i](t);
            if (result != 0) {
                printf("   prefetch test %d failed!\n", (int)i + 1);
                return result;
            }
        }
    }

    if (test_host_hvx() != 0) {
        return 1;
    }

    printf("Success!\n");
    return 0;
}
