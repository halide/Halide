#include "RemoveUndef.h"
#include "IREquality.h"
#include "IRMutator.h"
#include "IROperator.h"
#include "Scope.h"
#include "Substitute.h"

namespace Halide {
namespace Internal {

using std::vector;

namespace {

class RemoveUndef : public IRMutator {
public:
    // The condition under which the Expr being mutated is defined, or an
    // undefined Expr if it is unconditionally defined.
    Expr predicate;

    // Set when the node being mutated depends on an undef value and
    // must be removed. The mutated node is then meaningless.
    bool depends_on_undef = false;

    // Mutate a node, returning an undefined node if it depends on an
    // undef value.
    template<typename T>
    T mutate_if_defined(const T &node) {
        bool outer = depends_on_undef;
        depends_on_undef = false;
        T result = mutate(node);
        if (depends_on_undef) {
            result = T();
        }
        depends_on_undef = outer;
        return result;
    }

private:
    using IRMutator::visit;

    Scope<> dead_vars;

    Expr visit(const Variable *op) override {
        if (dead_vars.contains(op->name)) {
            depends_on_undef = true;
        }
        return op;
    }

    Expr visit(const Call *op) override {
        if (op->is_intrinsic(Call::undef)) {
            depends_on_undef = true;
        }
        return IRMutator::visit(op);
    }

    // Logical and where undefined Exprs are considered true
    Expr p_and(const Expr &a, const Expr &b) {
        if (!a.defined()) {
            return b;
        } else if (!b.defined()) {
            return a;
        } else if (a.same_as(b)) {
            return a;
        } else {
            return a && b;  // Combine the predicates
        }
    }

    // Logical or where undefined Exprs are considered true
    Expr p_or(const Expr &a, const Expr &b) {
        if (!a.defined() || !b.defined()) {
            return Expr();
        } else {
            return a || b;
        }
    }

    Expr visit(const Select *op) override {
        Expr cond = mutate(op->condition);
        Expr old_predicate = predicate;
        predicate = Expr();
        Expr t = mutate_if_defined(op->true_value);
        Expr t_predicate = predicate;
        predicate = Expr();
        Expr f = mutate_if_defined(op->false_value);
        Expr f_predicate = predicate;
        predicate = old_predicate;

        if (!t.defined() && !f.defined()) {
            depends_on_undef = true;
            return op;
        }

        if (!t.defined()) {
            // Swap the cases so that we only need to deal with the
            // case when false is not defined below.
            cond = Not::make(cond);
            std::swap(t, f);
            std::swap(t_predicate, f_predicate);
        }

        if (!f.defined()) {
            // We need to convert this to an if-then-else. We can ignore the
            // f_predicate because we're dropping that side entirely.
            predicate = p_and(p_and(predicate, t_predicate), cond);
            return t;
        }

        // Both sides are defined, and both sides may have a predicate, but we
        // don't care about the predicate of a side if we're evaluating to the
        // other side.
        predicate = p_and(p_and(predicate, p_or(!cond, t_predicate)), p_or(cond, f_predicate));

        if (cond.same_as(op->condition) &&
            t.same_as(op->true_value) &&
            f.same_as(op->false_value)) {
            return op;
        } else {
            return Select::make(cond, t, f);
        }
    }

    template<typename LetOrLetStmt>
    auto visit_let(const LetOrLetStmt *op) -> decltype(op->body) {
        // Visit an entire chain of lets in a single method to conserve stack space.
        struct Frame {
            const LetOrLetStmt *op;
            Expr new_value;
            ScopedBinding<> binding;
            Frame(const LetOrLetStmt *op, Expr v, Scope<> &scope)
                : op(op), new_value(std::move(v)),
                  binding(!new_value.defined(), scope, op->name) {
            }
        };
        vector<Frame> frames;

        decltype(op->body) result;
        do {
            frames.emplace_back(op, mutate_if_defined(op->value), dead_vars);
            result = op->body;
        } while ((op = result.template as<LetOrLetStmt>()));

        result = mutate(result);

        for (const auto &frame : reverse_view(frames)) {
            if (frame.new_value.defined()) {
                predicate = substitute(frame.op->name, frame.new_value, predicate);
                result = frame.op->with(frame.new_value, result);
            }
        }

        return result;
    }

    Expr visit(const Let *op) override {
        return visit_let(op);
    }

    Stmt visit(const LetStmt *op) override {
        return visit_let(op);
    }

    Stmt visit(const Store *op) override {
        predicate = Expr();
        Stmt stmt = IRMutator::visit(op);
        if (predicate.defined()) {
            stmt = IfThenElse::make(predicate, stmt);
            predicate = Expr();
        }
        return stmt;
    }

    Stmt visit(const Provide *op) override {
        vector<Expr> new_args;
        vector<Expr> args_predicates;
        for (const Expr &arg : op->args) {
            predicate = Expr();
            new_args.push_back(mutate(arg));
            args_predicates.push_back(predicate);
        }

        if (depends_on_undef) {
            return op;
        }

        for (size_t i = 1; i < args_predicates.size(); i++) {
            user_assert(equal(args_predicates[i - 1], args_predicates[i]))
                << "Conditionally-undef args in a Tuple should have the same conditions\n"
                << "  Condition " << i - 1 << ": " << args_predicates[i - 1] << "\n"
                << "  Condition " << i << ": " << args_predicates[i] << "\n";
        }

        vector<Expr> new_values;
        vector<Expr> values_predicates;
        for (const Expr &value : op->values) {
            predicate = Expr();
            Expr new_value = mutate_if_defined(value);
            if (new_value.defined()) {
                values_predicates.push_back(predicate);
                new_values.push_back(new_value);
            } else {
                new_values.push_back(undef(value.type()));
            }
        }

        if (values_predicates.empty()) {
            depends_on_undef = true;
            return op;
        }

        for (size_t i = 1; i < values_predicates.size(); i++) {
            user_assert(equal(values_predicates[i - 1], values_predicates[i]))
                << "Conditionally-undef values in a Tuple should have the same conditions\n"
                << "  Condition " << i - 1 << ": " << values_predicates[i - 1] << "\n"
                << "  Condition " << i << ": " << values_predicates[i] << "\n";
        }

        predicate = values_predicates[0];
        if (!args_predicates.empty()) {
            predicate = p_and(predicate, args_predicates[0]);
        }
        Expr new_pred = mutate(op->predicate);
        Stmt stmt = op->with(new_values, new_args, new_pred);
        if (predicate.defined()) {
            stmt = IfThenElse::make(predicate, stmt);
            predicate = Expr();
        }
        return stmt;
    }

    Stmt visit(const Block *op) override {
        // Visit a sequence of blocks in a single method to conserve stack space.
        vector<Stmt> stmts = Block::to_vector(op);
        vector<Stmt> new_stmts;
        new_stmts.reserve(stmts.size());
        bool unchanged = true;
        for (const Stmt &s : stmts) {
            Stmt new_s = mutate_if_defined(s);
            unchanged &= new_s.same_as(s);
            if (new_s.defined()) {
                new_stmts.push_back(std::move(new_s));
            }
        }

        if (new_stmts.empty()) {
            depends_on_undef = true;
            return op;
        } else if (unchanged) {
            return op;
        } else {
            return Block::make(new_stmts);
        }
    }

    Stmt visit(const IfThenElse *op) override {
        Expr condition = mutate(op->condition);
        Stmt then_case = mutate_if_defined(op->then_case);
        Stmt else_case = mutate_if_defined(op->else_case);

        if (!then_case.defined() && !else_case.defined()) {
            depends_on_undef = true;
            return op;
        }

        if (!then_case.defined()) {
            condition = Not::make(condition);
            std::swap(then_case, else_case);
        }

        return op->with(condition, then_case, else_case);
    }
};

}  // namespace

Stmt remove_undef(Stmt s) {
    RemoveUndef r;
    s = r.mutate_if_defined(s);
    internal_assert(!r.predicate.defined())
        << "Undefined expression leaked outside of a Store node: "
        << r.predicate << "\n";
    return s;
}

}  // namespace Internal
}  // namespace Halide
