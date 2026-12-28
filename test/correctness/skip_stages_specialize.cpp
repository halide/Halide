#include "Halide.h"

#include <string>
#include <vector>

using namespace Halide;
using namespace Halide::Internal;

// The .used and .loaded conditions of a Func realized inside one branch of an
// if (e.g. a specialization) should be defined at the top of that branch
// without mentioning the enclosing branch condition, while outer-realized
// producers still incorporate the branch condition into their own flags.
class CheckSkipStagesConditions : public IRMutator {
    using IRMutator::visit;

    Stmt visit(const LetStmt *op) override {
        if ((starts_with(op->name, "g.") || starts_with(op->name, "h.")) &&
            (ends_with(op->name, ".used") || ends_with(op->name, ".loaded"))) {
            num_inner_conditions++;
            if (expr_uses_var(op->value, "c")) {
                std::cerr << "Skip-stages condition mentions the specialization condition: "
                          << op->name << " = " << op->value << "\n";
                exit(1);
            }
        }
        if (starts_with(op->name, "f.") &&
            (ends_with(op->name, ".used") || ends_with(op->name, ".loaded"))) {
            num_outer_conditions++;
            if (expr_uses_var(op->value, "c")) {
                outer_mentions_c = true;
            }
        }
        return IRMutator::visit(op);
    }

public:
    int num_inner_conditions = 0;
    int num_outer_conditions = 0;
    bool outer_mentions_c = false;
};

int test_specialize_branch_flags() {
    Var x;
    Param<bool> c("c");
    Param<int> n("n");
    Func f("f"), g("g"), h("h"), out("out");
    f(x) = x;
    g(x) = f(x) * 2;
    h(x) = g(x) + g(x + 1);
    out(x) = select(c, 0, select(n > 3, h(x), 1));

    // g and h are realized in the two branches of the !c branch. f is
    // realized outside all of them, so f's flags still depend on c and on
    // whether g is used, while g's and h's local flags should not mention c.
    out.specialize(c);
    out.specialize(n > 10);
    f.compute_root();
    h.compute_at(out, x);
    g.compute_at(out, x);

    CheckSkipStagesConditions checker;
    out.add_custom_lowering_pass(&checker, nullptr);
    out.compile_jit();
    if (checker.num_inner_conditions == 0) {
        std::cerr << "Expected some branch-local skip-stages conditions\n";
        return 1;
    }
    if (checker.num_outer_conditions == 0 || !checker.outer_mentions_c) {
        std::cerr << "Expected outer Func f's skip-stages conditions to depend on c\n";
        return 1;
    }

    for (bool cv : {false, true}) {
        for (int nv : {0, 5, 15}) {
            c.set(cv);
            n.set(nv);
            Buffer<int> result = out.realize({16});
            for (int i = 0; i < 16; i++) {
                int correct = cv ? 0 : nv > 3 ? 4 * i + 2 :
                                                1;
                if (result(i) != correct) {
                    std::cerr << "result(" << i << ") = " << result(i)
                              << " instead of " << correct
                              << " for c = " << cv << ", n = " << nv << "\n";
                    return 1;
                }
            }
        }
    }

    return 0;
}

// Diamond DAG of branch-local Funcs feeding from a compute_root Func f.
// Lifting branch-local flags as shared LetStmts (rather than substituting their
// bodies) avoids O(2^depth) IR and compile-time blow-up.
int test_diamond_dag() {
    Var x;
    Param<bool> c("c");
    constexpr int depth = 30;
    std::vector<Param<bool>> pa, pb, qa, qb;

    Func f("f_diamond");
    f(x) = x + 1;
    f.compute_root();

    std::vector<Func> a, b;
    a.emplace_back("a0");
    b.emplace_back("b0");
    a[0](x) = f(x) * 2;
    b[0](x) = f(x) * 3;
    for (int i = 1; i <= depth; i++) {
        pa.emplace_back("pa_" + std::to_string(i));
        pb.emplace_back("pb_" + std::to_string(i));
        qa.emplace_back("qa_" + std::to_string(i));
        qb.emplace_back("qb_" + std::to_string(i));
        a.emplace_back("a" + std::to_string(i));
        b.emplace_back("b" + std::to_string(i));
        a[i](x) = select(pa.back(), a[i - 1](x), 0) + select(pb.back(), b[i - 1](x), 0);
        b[i](x) = select(qa.back(), a[i - 1](x), 0) + select(qb.back(), b[i - 1](x), 0);
    }

    Param<bool> use_a("use_a"), use_b("use_b");
    Func out("out_diamond");
    out(x) = select(c, 0, select(use_a, a[depth](x), 0) + select(use_b, b[depth](x), 0));
    out.specialize(c);
    for (int i = 0; i <= depth; i++) {
        a[i].compute_at(out, x);
        b[i].compute_at(out, x);
    }

    out.compile_jit();

    auto set_all = [&](bool v) {
        for (int i = 0; i < depth; i++) {
            pa[i].set(v);
            pb[i].set(v);
            qa[i].set(v);
            qb[i].set(v);
        }
        use_a.set(v);
        use_b.set(v);
    };

    // Case 1: c = true -> 0
    c.set(true);
    set_all(false);
    {
        Buffer<int> res = out.realize({8});
        for (int i = 0; i < 8; i++) {
            if (res(i) != 0) {
                std::cerr << "diamond c=true: res(" << i << ") = " << res(i) << "\n";
                return 1;
            }
        }
    }

    // Case 2: c = false, all disabled -> 0
    c.set(false);
    set_all(false);
    {
        Buffer<int> res = out.realize({8});
        for (int i = 0; i < 8; i++) {
            if (res(i) != 0) {
                std::cerr << "diamond disabled: res(" << i << ") = " << res(i) << "\n";
                return 1;
            }
        }
    }

    // Case 3: c = false, single path through a[depth] -> ... -> a[0] -> f
    c.set(false);
    set_all(false);
    use_a.set(true);
    for (int i = 0; i < depth; i++) {
        pa[i].set(true);
    }
    {
        Buffer<int> res = out.realize({8});
        for (int i = 0; i < 8; i++) {
            int correct = (i + 1) * 2;
            if (res(i) != correct) {
                std::cerr << "diamond path: res(" << i << ") = " << res(i)
                          << " instead of " << correct << "\n";
                return 1;
            }
        }
    }

    return 0;
}

// Many outer compute_root Funcs feeding a chain of sibling branch-local Funcs.
// Shared LetStmts keep IR size O(N) instead of O(N^2).
int test_multi_root_sibling_chain() {
    Var x;
    constexpr int N = 20;
    Param<bool> c("c");
    std::vector<Param<bool>> p;
    std::vector<Func> roots, intm;

    for (int i = 0; i < N; i++) {
        p.emplace_back("p_" + std::to_string(i));
        roots.emplace_back("root_" + std::to_string(i));
        roots[i](x) = x + i;
        roots[i].compute_root();
    }

    for (int i = 0; i < N; i++) {
        intm.emplace_back("intm_" + std::to_string(i));
        if (i == 0) {
            intm[i](x) = select(p[i], roots[i](x), 0);
        } else {
            intm[i](x) = select(p[i], intm[i - 1](x) + roots[i](x), 0);
        }
    }

    Func out("out_multi_root");
    out(x) = select(c, 0, intm[N - 1](x));
    out.specialize(c);
    for (int i = 0; i < N; i++) {
        intm[i].compute_at(out, x);
    }

    out.compile_jit();

    c.set(false);
    for (int i = 0; i < N; i++) {
        p[i].set(i >= N / 2);
    }
    Buffer<int> res = out.realize({8});
    for (int i = 0; i < 8; i++) {
        int correct = 0;
        for (int k = N / 2; k < N; k++) {
            correct += i + k;
        }
        if (res(i) != correct) {
            std::cerr << "multi_root: res(" << i << ") = " << res(i)
                      << " instead of " << correct << "\n";
            return 1;
        }
    }

    return 0;
}

// Nested specializations where a branch-local Func (g) inside an inner branch
// calls an outer compute_root Func (f) while g's consumer (h) is realized
// inside the outer branch.
int test_nested_specializations() {
    Var x;
    Param<bool> c1("c1"), c2("c2"), p("p"), q("q");
    Func f("f_nested"), g("g_nested"), h("h_nested"), out("out_nested");
    f(x) = x + 3;
    g(x) = select(p, f(x) * 2, 1);
    h(x) = select(c2, g(x) + 1, 5);
    out(x) = select(c1, 0, select(q, h(x), 7));

    f.compute_root();
    out.specialize(c1);
    h.compute_at(out, x).specialize(c2);
    g.compute_at(h, x);

    out.compile_jit();

    for (bool v1 : {false, true}) {
        for (bool v2 : {false, true}) {
            for (bool vp : {false, true}) {
                for (bool vq : {false, true}) {
                    c1.set(v1);
                    c2.set(v2);
                    p.set(vp);
                    q.set(vq);
                    Buffer<int> res = out.realize({8});
                    for (int i = 0; i < 8; i++) {
                        int gv = vp ? (i + 3) * 2 : 1;
                        int hv = v2 ? gv + 1 : 5;
                        int correct = v1 ? 0 : (vq ? hv : 7);
                        if (res(i) != correct) {
                            std::cerr << "nested: res(" << i << ") = " << res(i)
                                      << " instead of " << correct << "\n";
                            return 1;
                        }
                    }
                }
            }
        }
    }

    return 0;
}

int main(int argc, char **argv) {
    if (test_specialize_branch_flags() != 0 ||
        test_diamond_dag() != 0 ||
        test_multi_root_sibling_chain() != 0 ||
        test_nested_specializations() != 0) {
        return 1;
    }

    printf("Success!\n");
    return 0;
}
