#ifndef HALIDE_FUZZ_MINIMIZE_H_
#define HALIDE_FUZZ_MINIMIZE_H_

#include "Halide.h"
#include "IRGraphCXXPrinter.h"

#include <iostream>
#include <variant>

namespace Halide {
namespace Internal {

// Wrap a compiler call that may throw InternalError so fuzzers can report
// context and minimize rather than aborting immediately.
template<typename T>
struct SafeResult : std::variant<T, InternalError> {
    using std::variant<T, InternalError>::variant;
    bool ok() const {
        return this->index() == 0;
    }
    bool failed() const {
        return this->index() == 1;
    }
    const T &value() const {
        return std::get<T>(*this);
    }
};

inline SafeResult<Expr> safe_simplify(const Expr &e) {
    try {
        return simplify(e);
    } catch (InternalError &err) {
        std::cerr << "simplify threw on:\n"
                  << e << "\n"
                  << err.what() << "\n";
        return err;
    }
}

inline SafeResult<Expr> simplify_at_depth(int limit, const Expr &in) {
    try {
        return mutate_with(in, [&](auto *self, const Expr &e) {
            if (limit == 0) {
                return simplify(e);
            }
            limit--;
            Expr new_e = self->mutate_base(e);
            limit++;
            return new_e;
        });
    } catch (InternalError &err) {
        return err;
    }
}

inline Expr substitute_node(const Expr &root, const Expr &target, const Expr &replacement) {
    return mutate_with(root, [&](auto *self, const Expr &e) -> Expr {
        if (e.same_as(target)) {
            return replacement;
        }
        return self->mutate_base(e);
    });
}

// Generic bottom-up expression minimizer. Given a failing `expr` and a
// predicate `still_fails(candidate)` returning true when `candidate` reproduces
// the bug, shrinks `expr` via:
//   1. Finding the smallest failing subexpression.
//   2. Depth-limited simplification of subtrees.
//   3. Replacing non-constant subtrees with 0/1 constants.
template<typename Pred>
Expr minimize_failing_expr(Expr expr, Pred &&still_fails) {
    // Pass 1: find smallest failing subexpression (bottom-up).
    Expr best = expr;
    bool found_sub = false;
    mutate_with(expr, [&](auto *self, const Expr &e) {
        self->mutate_base(e);
        if (!found_sub && e.defined() && e.type().bits() > 0 && !e.same_as(expr)) {
            if (still_fails(e)) {
                best = e;
                found_sub = true;
            }
        }
        return e;
    });

    // Pass 2: try depth-limited simplification to collapse unaffected subtrees.
    for (int depth = 1; depth <= 3; depth++) {
        SafeResult<Expr> res = simplify_at_depth(depth, best);
        if (res.ok() && !equal(res.value(), best) && still_fails(res.value())) {
            best = res.value();
            break;
        }
    }

    // Pass 3: greedily replace non-constant children with 0 or 1.
    bool improved = true;
    for (int round = 0; round < 4 && improved; round++) {
        improved = false;
        best = mutate_with(best, [&](auto *self, const Expr &e) -> Expr {
            if (e.same_as(best) || is_const(e) || !e.defined() || e.type().bits() == 0) {
                return self->mutate_base(e);
            }
            for (int cval : {0, 1}) {
                Expr replacement = make_const(e.type(), cval);
                Expr candidate = substitute_node(best, e, replacement);
                if (!equal(candidate, best) && still_fails(candidate)) {
                    improved = true;
                    return replacement;
                }
            }
            return self->mutate_base(e);
        });
    }

    return best;
}

inline void print_expr_repro(std::ostream &os, const Expr &expr) {
    os << "Final test case: " << expr << "\n\nC++ code:\n\n";
    IRGraphCXXPrinter printer(os);
    printer.print(expr);
    if (auto it = printer.node_names.find(expr.get()); it != printer.node_names.end()) {
        os << "Expr final_expr = " << it->second << ";\n\n";
    }
}

}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_FUZZ_MINIMIZE_H_
