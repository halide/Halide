#include "SkipStages.h"
#include "Bounds.h"
#include "CSE.h"
#include "Debug.h"
#include "ExprUsesVar.h"
#include "IREquality.h"
#include "IRMutator.h"
#include "IROperator.h"
#include "IRPrinter.h"
#include "Scope.h"
#include "Simplify.h"
#include "Substitute.h"
#include "UniquifyVariableNames.h"

#include <iterator>
#include <utility>

namespace Halide {
namespace Internal {

// This lowering pass skips run produce nodes and sometimes allocating for
// stages where the result can't affect the output. It's essentially computation
// and allocation bounds inference but simpler. For each production, instead of
// inferring the bounds to compute, we want to infer a single boolean that tells
// us whether or not to run it. For each allocation, instead of inferring the
// region to allocate, we want to infer a single boolean that tells us whether
// or not to allocate.
//
// Like with bounds inference, if we infer this from scratch for each Func,
// using the conditions under which its consumers are computed, we'd get a
// quadratic blow-up in the size of these conditions as you go along the from
// the output to the inputs. Instead, for each stage, we want the condition
// under which it will be computed in terms of symbolic variables that signify
// whether or not its immediate consumers are going to be computed. These
// conditions can depend on loop variables, so we potentially need a fresh set
// of these variables at each loop level that contains produce nodes.

namespace {

// A prepass to rule out certain pieces of IR as uninteresting, to speed up the
// main pass.
class SkipStagesAnalysis : public IRVisitor {
    using IRVisitor::visit;

    // Is the visitor currently inside the condition of an IfThenElse or a
    // Select (note: *not* one of the branches - the condition itself)
    bool in_condition = false;

    // What is the nearest enclosing conditional node for the realize node of
    // each func. nullptr for outputs, because they don't have realize nodes.
    std::map<size_t, const IRNode *> conditional_around_realize_node;

    // What is the current nearest enclosing conditional node.
    const IRNode *enclosing_conditional = nullptr;

    Scope<const IRNode *> conditional_around_let;
    std::set<std::string> unconditionally_used_vars;

    void visit(const Select *op) override {
        {
            ScopedValue<bool> bind(in_condition, true);
            op->condition.accept(this);
        }
        {
            ScopedValue<const IRNode *> bind(enclosing_conditional, op);
            op->true_value.accept(this);
            op->false_value.accept(this);
        }
    }

    void visit(const IfThenElse *op) override {
        {
            ScopedValue<bool> bind(in_condition, true);
            op->condition.accept(this);
        }
        {
            ScopedValue<const IRNode *> bind(enclosing_conditional, op);
            op->then_case.accept(this);
            if (op->else_case.defined()) {
                op->else_case.accept(this);
            }
        }
    }

    // Have we encountered a Var or Call used inside a condition. If this
    // happens in the value field of a let, then that let name should also be
    // marked as interesting, because it could show up in a .used or .loaded
    // condition.
    bool found_var_used_in_condition = false;

    template<typename LetOrLetStmt>
    void visit_let(const LetOrLetStmt *op) {
        {
            ScopedBinding<const IRNode *> bind_cond(conditional_around_let,
                                                    op->name,
                                                    enclosing_conditional);
            op->body.accept(this);
        }
        {
            ScopedValue<bool> bind(in_condition, in_condition ||
                                                     interesting_vars.count(op->name));
            bool old = found_var_used_in_condition;
            found_var_used_in_condition = false;

            if (!unconditionally_used_vars.count(op->name)) {
                // All let uses are within enclosing conditionals that are
                // further in than this one, so we if just visit the value, we
                // may incorrectly think that the value is unconditionally
                // used. Add a new enclosing conditional that isn't going to
                // match the one around the realize node. The choice is
                // arbitrary. We'll pick the let node itself.
                ScopedValue<const IRNode *> bind(enclosing_conditional, op);
                interesting_vars.insert(op->name);
                op->value.accept(this);
            } else {
                unconditionally_used_vars.erase(op->name);
                op->value.accept(this);
            }

            if (found_var_used_in_condition) {
                // The value referred to a var or call that gets used in a
                // condition somewhere, therefore this Let could also get
                // hoisted into a condition at some point.
                interesting_vars.insert(op->name);
            }
            // Is this expression interesting? I.e. might it show up in a .used
            // or .loaded? Either the body Expr was interesting in its own right
            // (referred to something used in a conditional somewhere), or the
            // value was interesting, and presumably the value is used in the
            // body.
            found_var_used_in_condition = found_var_used_in_condition || old;
        }
    }

    void visit(const LetStmt *op) override {
        visit_let(op);
    }

    void visit(const Let *op) override {
        visit_let(op);
    }

    void visit(const Block *op) override {
        // Reverse order
        op->rest.accept(this);
        op->first.accept(this);
    }

    Scope<> in_produce;
    void visit(const ProducerConsumer *op) override {
        size_t id = func_id.at(op->name);

        if (op->is_producer &&
            !unconditionally_used_funcs.count(id) &&
            conditional_around_realize_node.count(id)) {
            // This node could have an if statement injected here
            ScopedValue<const IRNode *> s(enclosing_conditional, op);
            ScopedBinding<> bind(in_produce, op->name);
            op->body.accept(this);
        } else {
            // Either it's a consume, or it's used unconditionally outside of
            // and after this produce node (remember we're iterating in reverse
            // order), or it's an output (there is no enclosing realize node).
            op->body.accept(this);
        }
    }

    Scope<> in_realize;
    void visit(const Realize *op) override {
        size_t id = func_id.at(op->name);

        // There may have already been a Realize node for this Func. We need to
        // analyze this node from scratch.
        unconditionally_used_funcs.erase(id);

        conditional_around_realize_node[id] = enclosing_conditional;

        // Don't consider the realization bounds, which can't contain Func uses,
        // or the new or free exprs, which can't access Func data.
        {
            ScopedBinding<> bind(in_realize, op->name);
            op->body.accept(this);
        }

        if (conditionally_used_funcs.count(id)) {
            // Was used conditionally in a different Realize node, and used
            // unconditionally in this one.
            unconditionally_used_funcs.erase(id);
        } else if (!unconditionally_used_funcs.count(id)) {
            // Was used conditionally in this Realize node.
            conditionally_used_funcs.insert(id);
        }
    }

    void visit(const Call *op) override {
        if (op->call_type == Call::Halide) {
            if (in_condition) {
                interesting_vars.insert(op->name);
                found_var_used_in_condition = true;
            }
            size_t id = func_id.at(op->name);
            if (!in_produce.contains(op->name) &&
                enclosing_conditional == conditional_around_realize_node[id]) {
                unconditionally_used_funcs.insert(id);
            }
        }
        IRVisitor::visit(op);
    }

    void visit(const Variable *op) override {
        if (in_condition) {
            interesting_vars.insert(op->name);
            found_var_used_in_condition = true;
        }
        if (const IRNode *const *c = conditional_around_let.find(op->name);
            c &&
            *c == enclosing_conditional) {
            unconditionally_used_vars.insert(op->name);
        }
        if (op->type.is_handle()) {
            auto it = func_id.find(op->name);
            if (it != func_id.end() &&
                in_realize.contains(op->name) &&
                !in_produce.contains(op->name) &&
                enclosing_conditional == conditional_around_realize_node[it->second]) {
                unconditionally_used_funcs.insert(it->second);
            }
        }
    }

public:
    SkipStagesAnalysis(const std::map<std::string, size_t> &func_id)
        : func_id(func_id) {
    }

    const std::map<std::string, size_t> func_id;

    // Vars which could conceivably end up in a skip-stages predicate. These are
    // the ones that are used (possibly transitively) in conditions in Select or
    // IfThenElse nodes.
    std::set<std::string> interesting_vars;

    // All Funcs that are unconditionally called within the scope of at least
    // one of their Realize nodes (and therefore could never be skipped so we
    // don't need to worry about them in the mutator below)
    std::set<size_t> unconditionally_used_funcs;

    // All Funcs that are conditionally called within the scope of at least one
    // of their Realize nodes, and therefore must not be added to
    // unconditionally_used_funcs.
    std::set<size_t> conditionally_used_funcs;
};

class CollectVars : public IRGraphVisitor {
    using IRGraphVisitor::visit;

    const Scope<> &candidates;
    std::set<std::string> &found;

    void visit(const Variable *op) override {
        if (candidates.contains(op->name)) {
            found.insert(op->name);
        }
    }

public:
    CollectVars(const Scope<> &candidates, std::set<std::string> &found)
        : candidates(candidates), found(found) {
    }
};

class SkipStages : public IRMutator {
public:
    SkipStages(const SkipStagesAnalysis &analysis, const std::vector<std::string> &name_for_id)
        : analysis(analysis), name_for_id(name_for_id) {
    }

    Stmt emit_outermost_defs(Stmt s) {
        if (inner_unbound_use_of_used_or_loaded_vars) {
            s = emit_defs(s);
        }
        if (need_uniquify) {
            s = uniquify_variable_names(s);
        }
        return s;
    }

protected:
    const SkipStagesAnalysis &analysis;
    const std::vector<std::string> &name_for_id;

    using IRMutator::visit;

    struct FuncInfo {
        // Condition under which values are used and need to be correct.
        Expr used;

        // Condition under which values are accessed, but don't need to be
        // correct. May be distinct from used if the calls to this Func are
        // guarded by selects.
        Expr loaded;
    };

    struct FuncKey {
        size_t id;
        // 0 for the live realization of Func `id`; > 0 for a lifted
        // branch-local flag helper shared by outer-realized Funcs.
        size_t instance = 0;

        bool operator<(const FuncKey &other) const {
            if (id != other.id) {
                return id < other.id;
            }
            return instance < other.instance;
        }
    };

    size_t next_branch_instance = 0;

    // Conditions for each Func that describe how it is used in the Stmt just
    // mutated, and any Stmts that come after it in the same enclosing loop
    // body. (TODO: worry about fork)
    std::map<FuncKey, FuncInfo> func_info;

    // Might there be nested lets with the same name? Set to true if we ever
    // stamp down a .used let more than once for the same Func.
    bool need_uniquify = false;

    // Func keys for which we have ever stamped down a .used or .loaded let.
    std::set<FuncKey> lets_emitted;

    // Have we made use of .used or .loaded vars that haven't been wrapped in a
    // LetStmt yet (while iterating from inside out)?
    bool inner_unbound_use_of_used_or_loaded_vars = false;

    // Information about called funcs in the value field of let nodes
    std::map<std::string, std::map<FuncKey, FuncInfo>> let_value_func_info;

    Stmt emit_defs(Stmt stmt) {
        return emit_defs(std::move(stmt), func_info);
    }

    Stmt emit_defs(Stmt stmt, const std::map<FuncKey, FuncInfo> &info) {
        for (const auto &p : info) {
            if (p.second.used.defined()) {
                stmt = LetStmt::make(used_var_name(p.first), simplify(p.second.used), stmt);
            }
            if (p.second.loaded.defined()) {
                stmt = LetStmt::make(loaded_var_name(p.first), simplify(p.second.loaded), stmt);
            }
            need_uniquify |= !lets_emitted.insert(p.first).second;
        }
        return stmt;
    }

    Stmt visit(const Block *op) override {
        // We want to iterate in reverse, which really just requires changing
        // the block visitor.
        Stmt rest = mutate(op->rest);
        Stmt first = mutate(op->first);
        if (first.same_as(op->first) &&
            rest.same_as(op->rest)) {
            return op;
        } else {
            return Block::make(std::move(first), std::move(rest));
        }
    }

    Expr visit(const Call *op) override {
        if (op->name == "halide_memoization_cache_lookup") {
            // The buffer reference in a cache lookup doesn't count as a use -
            // it's an out parameter. However, do *do* need to conditionalize
            // the lookup on whether or not the buffer needs to be allocated.
            Expr last_arg = op->args.back();
            const Call *c = last_arg.as<Call>();
            internal_assert(c &&
                            c->is_intrinsic(Call::make_struct) &&
                            !c->args.empty())
                << last_arg;
            const Variable *v = c->args[0].as<Variable>();
            internal_assert(v);
            auto it = analysis.func_id.find(v->name);
            internal_assert(it != analysis.func_id.end());
            size_t func = it->second;
            FuncKey key{func};
            if (func_info.find(key) != func_info.end()) {
                return Call::make(op->type, Call::if_then_else, {loaded_var(key), Expr(op), make_zero(op->type)}, Call::PureIntrinsic);
            } else {
                // Not in the func info map, so it must be unconditionally used.
                return op;
            }
        }

        Expr e = IRMutator::visit(op);
        if (op->call_type == Call::Halide) {
            size_t id = analysis.func_id.at(op->name);
            if (!analysis.unconditionally_used_funcs.count(id)) {
                // We're unconditionally used. Clobber any existing info.
                func_info[{id}] = FuncInfo{const_true(), const_true()};
            }
        }
        return e;
    }

    Expr visit(const Variable *op) override {
        if (op->type == halide_type_of<halide_buffer_t *>()) {
            auto it = analysis.func_id.find(op->name);
            if (it != analysis.func_id.end() &&
                !analysis.unconditionally_used_funcs.count(it->second)) {
                // Conservatively assume any use of a .buffer symbol depends on
                // the Func being allocated and the values being correct.
                func_info[{it->second}] = FuncInfo{const_true(), const_true()};
            }
        }
        if (auto it = let_value_func_info.find(op->name);
            it != let_value_func_info.end()) {
            // The value is taken, but it is not actually evaluated here (that already happened)
            merge_func_info(&func_info, it->second, const_true(), const_false());
        }
        return op;
    }

    Expr make_and(const Expr &a, const Expr &b) {
        if (is_const_zero(a) || is_const_one(b) || a.same_as(b)) {
            return a;
        } else if (is_const_zero(b) || is_const_one(a)) {
            return b;
        } else {
            return a && b;
        }
    }

    Expr make_or(const Expr &a, const Expr &b) {
        if (is_const_one(a) || is_const_zero(b) || a.same_as(b)) {
            return a;
        } else if (is_const_one(b) || is_const_zero(a)) {
            return b;
        } else {
            return a || b;
        }
    }

    // select on bools that collapses select(c, X, X) -> X and the
    // constant-cond cases.
    Expr make_select(const Expr &c, const Expr &t, const Expr &f) {
        if (is_const_one(c)) {
            return t;
        }
        if (is_const_zero(c)) {
            return f;
        }
        if (t.same_as(f)) {
            return t;
        }
        return select(c, t, f);
    }

    void merge_func_info(std::map<FuncKey, FuncInfo> *old,
                         const std::map<FuncKey, FuncInfo> &new_info,
                         const Expr &used = Expr{},
                         const Expr &evaluated = Expr{}) {
        for (const auto &it : new_info) {
            if (it.first.instance != 0) {
                // Lifted branch-flag helpers have globally unique keys and
                // represent branch-local predicates; enclosing conditions are
                // ANDed into the outer-realized Funcs that reference them.
                auto [p, inserted] = old->try_emplace(it.first, it.second);
                internal_assert(inserted);
                continue;
            }
            FuncInfo fi = it.second;
            if (used.defined()) {
                fi.used = make_and(fi.used, used);
            }
            if (evaluated.defined()) {
                fi.loaded = make_and(fi.loaded, evaluated);
            }
            auto [p, inserted] = old->try_emplace(it.first, fi);
            if (!inserted) {
                // Merge with any existing info
                p->second.used = make_or(p->second.used, fi.used);
                p->second.loaded = make_or(p->second.loaded, fi.loaded);
            }
        }
    }

    // Is an Expr safe to lift into a .used or .loaded condition.
    bool may_lift(const Expr &e) {
        bool result = true;
        visit_with(e, [&](auto *self, const Call *op) {
            if (!op->is_pure() && op->call_type != Call::Halide) {
                result = false;
            } else {
                self->visit_base(op);
            }
        });
        return result;
    }

    // Come up with an upper bound for the truth value of an expression with the
    // given var eliminated.
    Expr relax_over_var(const Expr &e, const std::string &var) {
        Scope<Interval> domain;
        domain.push(var, Interval::everything());
        // Merging used/loaded predicates can form shared DAGs. Bounds analysis
        // visits trees, so introduce let bindings before eliminating the variable.
        Interval in = bounds_of_expr_in_scope(common_subexpression_elimination(e), domain);
        if (!in.has_upper_bound()) {
            return const_true();
        } else {
            return simplify(in.max);
        }
    }

    // Come up with an upper bound for the truth value of an expression with any
    // calls to the given func eliminated.
    Expr relax_over_calls(const Expr &e, const std::string &func) {
        const std::string var_name = unique_name('t');
        const Expr var = Variable::make(Int(32), var_name);
        Expr relaxed =
            mutate_with(e,
                        [&](auto *self, const Call *op) {
                            if (op->call_type == Call::Halide && op->name == func) {
                                return cast(op->type, var);
                            }
                            return self->visit_base(op);
                        });
        return relax_over_var(relaxed, var_name);
    }

    Expr visit(const Select *op) override {
        if (!may_lift(op->condition)) {
            return IRMutator::visit(op);
        }

        std::map<FuncKey, FuncInfo> old;
        old.swap(func_info);
        mutate(op->true_value);
        std::map<FuncKey, FuncInfo> true_info;
        true_info.swap(func_info);
        mutate(op->false_value);
        // func_info now holds the false-branch info.

        auto merge_into_old = [&](FuncKey key, const Expr &u, const Expr &l) {
            auto [q, inserted] = old.try_emplace(key, FuncInfo{u, l});
            if (!inserted) {
                q->second.used = make_or(q->second.used, u);
                q->second.loaded = make_or(q->second.loaded, l);
            }
        };

        for (auto &p : func_info) {
            FuncKey key = p.first;
            auto it_t = true_info.find(key);
            Expr u, l;
            // Select evaluates both sides but only uses one, so `loaded` is
            // the unconditional OR of the two branches while `used` is gated
            // by the condition.
            if (it_t != true_info.end()) {
                u = make_select(op->condition, it_t->second.used, p.second.used);
                l = make_or(it_t->second.loaded, p.second.loaded);
                true_info.erase(it_t);
            } else {
                u = make_and(p.second.used, !op->condition);
                l = p.second.loaded;
            }
            merge_into_old(key, u, l);
        }
        // The keys left in true_info are the ones that were only touched
        // on the true branch (the ones present in both branches were
        // combined and erased in the loop above).
        for (auto &p : true_info) {
            FuncKey key = p.first;
            Expr u = make_and(p.second.used, op->condition);
            Expr l = p.second.loaded;
            merge_into_old(key, u, l);
        }
        func_info.clear();
        old.swap(func_info);
        mutate(op->condition);  // Check for any calls in the condition

        return op;
    }

    Stmt mutate_conditional_stmt(const Stmt &s, const Expr &condition, bool is_branch = false) {
        std::map<FuncKey, FuncInfo> old;
        old.swap(func_info);
        Stmt stmt = mutate(s);
        if (is_branch && !in_vector_loop && !in_sliding_loop()) {
            // For Funcs realized inside this branch (instance == 0 and not in
            // ids_in_realize), their Realize and Produce nodes live strictly
            // inside the branch, so define their .used and .loaded vars at the
            // branch's top. Lifting them out instead would AND in the enclosing
            // branch condition (e.g. negations of earlier specializations) and
            // merge them with realizations in other branches, preventing dead
            // realizations in a branch from being skipped. Funcs realized
            // outside the branch (and any lifted helpers from nested branches)
            // stay in func_info so outer-realized Funcs still get the branch
            // condition ANDed in by merge_func_info below.
            std::map<FuncKey, FuncInfo> inner;
            Scope<> inner_vars;
            for (auto it = func_info.begin(); it != func_info.end();) {
                if (it->first.instance == 0 && !ids_in_realize.count(it->first.id)) {
                    // Realized inside this branch: emit locally at branch top.
                    it->second.used = simplify(it->second.used);
                    it->second.loaded = simplify(it->second.loaded);
                    inner_vars.push(used_var_name(it->first));
                    inner_vars.push(loaded_var_name(it->first));
                    inner.insert(*it);
                    it = func_info.erase(it);
                } else {
                    // Realized outside this branch (or a lifted helper from a
                    // nested branch): keep in func_info to lift out.
                    ++it;
                }
            }
            if (!inner.empty()) {
                stmt = emit_defs(stmt, inner);
                if (!func_info.empty()) {
                    // inner's defs may reference outer vars still in func_info
                    // (e.g. a consumer or lifted helper from a nested branch).
                    inner_unbound_use_of_used_or_loaded_vars = true;
                }
                // Outer-realized Funcs (and nested-branch helpers) remaining in
                // func_info may refer to the branch-local vars just emitted.
                // Lift only the transitively needed inner flags as shared
                // LetStmt entries under fresh branch instance keys rather than
                // substituting their bodies into each outer Func, which would
                // blow up on diamond DAGs or when many outer Funcs share inner
                // stages.
                std::set<std::string> needed;
                CollectVars collector(inner_vars, needed);
                for (const auto &p : func_info) {
                    if (p.second.used.defined()) {
                        collector(p.second.used);
                    }
                    if (p.second.loaded.defined()) {
                        collector(p.second.loaded);
                    }
                }
                if (!needed.empty()) {
                    // Ascending id order (producers before consumers) discovers
                    // all transitive dependencies in a single pass.
                    for (const auto &in : inner) {
                        if (needed.count(used_var_name(in.first))) {
                            collector(in.second.used);
                        }
                        if (needed.count(loaded_var_name(in.first))) {
                            collector(in.second.loaded);
                        }
                    }

                    // Descending id order (consumers before producers) lets us
                    // fold constants and bare variable aliases inline while
                    // lifting compound predicates as shared FuncKey LetStmts.
                    // Every entry in renames is a 1-node Expr (const or
                    // Variable), so substitute(renames, ...) cannot grow IR.
                    const size_t first_new_instance = next_branch_instance + 1;
                    std::map<std::string, Expr> renames;
                    auto lift_flag = [&](size_t id, const std::string &orig_name, const Expr &expr, bool is_used) {
                        Expr val = expr;
                        if (expr_uses_vars(val, inner_vars)) {
                            val = substitute(renames, common_subexpression_elimination(val));
                            val = simplify(val);
                        }
                        if (is_const(val) || val.as<Variable>()) {
                            renames.emplace(orig_name, std::move(val));
                        } else {
                            FuncKey key{id, ++next_branch_instance};
                            if (is_used) {
                                func_info[key].used = std::move(val);
                                renames.emplace(orig_name, used_var(key));
                            } else {
                                func_info[key].loaded = std::move(val);
                                renames.emplace(orig_name, loaded_var(key));
                            }
                            inner_unbound_use_of_used_or_loaded_vars = true;
                        }
                    };
                    for (auto it = inner.rbegin(); it != inner.rend(); ++it) {
                        const std::string l_name = loaded_var_name(it->first);
                        if (needed.count(l_name)) {
                            lift_flag(it->first.id, l_name, it->second.loaded, false);
                        }
                        const std::string u_name = used_var_name(it->first);
                        if (needed.count(u_name)) {
                            lift_flag(it->first.id, u_name, it->second.used, true);
                        }
                    }

                    for (auto &p : func_info) {
                        if (p.first.instance >= first_new_instance) {
                            continue;
                        }
                        for (Expr *e : {&p.second.used, &p.second.loaded}) {
                            if (!e->defined() || !expr_uses_vars(*e, inner_vars)) {
                                continue;
                            }
                            Expr orig = *e;
                            *e = substitute(renames, common_subexpression_elimination(*e));
                            if (!e->same_as(orig)) {
                                *e = simplify(*e);
                            }
                            internal_assert(!expr_uses_vars(*e, inner_vars))
                                << "Unbound branch-local skip-stages var in: " << *e << "\n";
                        }
                    }
                }
            }
        }
        merge_func_info(&old, func_info, condition, condition);
        old.swap(func_info);
        return stmt;
    }

    Stmt visit(const IfThenElse *op) override {
        if (!may_lift(op->condition)) {
            // We won't be able to lift the condition
            return IRMutator::visit(op);
        }

        Stmt then_case = mutate_conditional_stmt(op->then_case, op->condition, true);
        Stmt else_case;
        if (op->else_case.defined()) {
            else_case = mutate_conditional_stmt(op->else_case, !op->condition, true);
        }
        mutate(op->condition);
        if (then_case.same_as(op->then_case) &&
            else_case.same_as(op->else_case)) {
            return op;
        } else {
            return IfThenElse::make(op->condition, then_case, else_case);
        }
    }

    template<typename T>
    auto visit_let(const T *op) -> decltype(op->body) {
        const T *orig = op;

        // Peel off any uninteresting lets without wasting stack frames.
        std::vector<std::pair<std::string, Expr>> containing_lets;
        decltype(op->body) body;
        while (op && !analysis.interesting_vars.count(op->name)) {
            containing_lets.emplace_back(op->name, op->value);
            mutate(op->value);  // Just visit the value
            body = op->body;
            op = body.template as<T>();
        }

        bool changed = false;
        if (op) {
            std::map<FuncKey, FuncInfo> old;
            old.swap(func_info);
            // Use a separate sub func_info map while visiting the value, as
            // uses of Funcs in a let value don't necessarily mean direct
            // dependence on the value for the value of this node. It depends
            // how the let value itself is used inside the body.
            mutate(op->value);
            bool value_calls_interesting_funcs = false;
            if (!func_info.empty()) {
                // The .used conditions come from how the associated Variable is
                // used, but the loads are done here and now. So we need to
                // merge the loads eagerly, and the uses when we see mentions of
                // the Variable.
                merge_func_info(&old, func_info, const_false());
                let_value_func_info.emplace(op->name, std::move(func_info));
                value_calls_interesting_funcs = true;
            }
            func_info.clear();

            body = mutate(op->body);

            internal_assert(body.defined());
            if (may_lift(op->value)) {
                for (auto &it : func_info) {
                    if (it.second.used.defined() && expr_uses_var(it.second.used, op->name)) {
                        it.second.used = Let::make(op->name, op->value, it.second.used);
                    }
                    if (it.second.loaded.defined() && expr_uses_var(it.second.loaded, op->name)) {
                        it.second.loaded = Let::make(op->name, op->value, it.second.loaded);
                    }
                }
            } else {
                // Treat the let value as an unknown
                for (auto &it : func_info) {
                    if (it.second.used.defined() && expr_uses_var(it.second.used, op->name)) {
                        it.second.used = relax_over_var(it.second.used, op->name);
                    }
                    if (it.second.loaded.defined() && expr_uses_var(it.second.loaded, op->name)) {
                        it.second.loaded = relax_over_var(it.second.loaded, op->name);
                    }
                }
            }
            merge_func_info(&old, func_info);
            old.swap(func_info);

            if (value_calls_interesting_funcs) {
                let_value_func_info.erase(op->name);
            }
            if (body.same_as(op->body)) {
                body = op;
            } else {
                internal_assert(body.defined());
                body = T::make(op->name, op->value, std::move(body));
                changed = true;
            }
        } else if (std::is_same_v<T, LetStmt>) {
            // It was a LetStmt originally, but we've peeled all the lets away
            // and declared them uninteresting. Just mutate the body.
            auto new_body = mutate(body);
            changed = !new_body.same_as(body);
            body = std::move(new_body);
        } else {
            // It was a Let originally, but we've peeled all the lets away and
            // declared them uninteresting. Just visit the body, but we don't
            // care about the result because we're not mutating Exprs here.
            mutate(body);
        }

        // Rewrap any uninteresting lets
        for (auto &[var, value] : reverse_view(containing_lets)) {
            if (changed) {
                body = T::make(var, std::move(value), std::move(body));
            }
        }

        if (changed) {
            internal_assert(body.defined());
            return body;
        } else {
            return orig;
        }
    }

    Expr visit(const Let *op) override {
        return visit_let(op);
    }

    Stmt visit(const LetStmt *op) override {
        return visit_let(op);
    }

    std::string used_var_name(FuncKey key) const {
        if (key.instance == 0) {
            return name_for_id[key.id] + ".used";
        }
        return name_for_id[key.id] + ".b" + std::to_string(key.instance) + ".used";
    }

    Expr used_var(FuncKey key) const {
        return Variable::make(Bool(), used_var_name(key));
    }

    std::string loaded_var_name(FuncKey key) const {
        if (key.instance == 0) {
            return name_for_id[key.id] + ".loaded";
        }
        return name_for_id[key.id] + ".b" + std::to_string(key.instance) + ".loaded";
    }

    Expr loaded_var(FuncKey key) const {
        return Variable::make(Bool(), loaded_var_name(key));
    }

    Scope<> in_realize;
    Scope<> in_realize_and_produce_or_consume;

    // The ids of Funcs with a Realize node enclosing the current Stmt.
    // A multiset because Funcs in a compute_with group share an id.
    std::multiset<size_t> ids_in_realize;

    // Are we inside a Func's realization outside its produce and consume nodes
    // (e.g. a sliding window loop)?
    bool in_sliding_loop() const {
        return in_realize_and_produce_or_consume.size() < in_realize.size();
    }

    Stmt visit(const ProducerConsumer *op) override {
        size_t id = analysis.func_id.at(op->name);
        const bool unconditionally_used = analysis.unconditionally_used_funcs.count(id);

        if (op->is_producer && !unconditionally_used) {
            // The body of this is conditional, based on a yet-to-be defined symbolic value.
            FuncKey key{id};
            Expr used = used_var(key);
            Stmt body;

            auto it = func_info.try_emplace(key, FuncInfo{const_false(), const_false()}).first;

            // Save the info about how this Func is called. We don't
            // care about self-calls in the produce node.
            FuncInfo fi = it->second;
            ScopedBinding<> bind_if(in_realize.contains(op->name),
                                    in_realize_and_produce_or_consume, op->name);

            body = mutate_conditional_stmt(op->body, used);
            // Restore the info about how this Func is called. Calls to
            // it in its own producer don't count towards skip stages
            // analysis.
            it->second = fi;
            body = IfThenElse::make(used, body);
            inner_unbound_use_of_used_or_loaded_vars = true;

            return op->with(body);
        } else {
            ScopedBinding<> bind_if(!unconditionally_used &&
                                        in_realize.contains(op->name),
                                    in_realize_and_produce_or_consume, op->name);

            Stmt s = IRMutator::visit(op);

            if (analysis.interesting_vars.count(op->name)) {
                for (auto &p : func_info) {
                    if (p.second.used.defined()) {
                        p.second.used = relax_over_calls(p.second.used, op->name);
                    }
                    if (p.second.loaded.defined()) {
                        p.second.loaded = relax_over_calls(p.second.loaded, op->name);
                    }
                }
            }

            return s;
        }
    }

    Stmt visit(const Realize *op) override {
        size_t id = analysis.func_id.at(op->name);
        if (analysis.unconditionally_used_funcs.count(id)) {
            return IRMutator::visit(op);
        }

        Stmt body;
        {
            ScopedBinding<> bind(in_realize, op->name);
            auto pos = ids_in_realize.insert(id);
            body = mutate(op->body);
            ids_in_realize.erase(pos);
        }
        Expr condition = mutate(op->condition);
        FuncKey key{id};
        auto it = func_info.find(key);
        if (it != func_info.end()) {
            if (!is_const_one(it->second.loaded)) {
                inner_unbound_use_of_used_or_loaded_vars = true;
                condition = condition && loaded_var(key);
            }
        }

        // We don't need to visit the bounds, because there can't be call nodes
        // in them.
        return op->with(op->bounds, condition, body);
    }

    bool in_vector_loop = false;

    Stmt visit(const For *op) override {
        ScopedValue<bool> s(in_vector_loop,
                            in_vector_loop || op->for_type == ForType::Vectorized);
        bool old_inner_unbound_uses = inner_unbound_use_of_used_or_loaded_vars;
        inner_unbound_use_of_used_or_loaded_vars = false;

        std::map<FuncKey, FuncInfo> old;
        old.swap(func_info);

        Stmt body;
        body = mutate(op->body);
        // There can't be calls in the min and extent, so no need to visit;
        // those.

        bool may_emit =
            !in_vector_loop &&
            !in_sliding_loop() &&
            inner_unbound_use_of_used_or_loaded_vars;

        Stmt body_before = body;
        if (may_emit) {
            body = emit_defs(body);
        }

        // Now relax all the conditions that depend on this loop variable.
        bool anything_depended_on_loop_var = false;
        for (auto &p : func_info) {
            if (p.second.used.defined() && expr_uses_var(p.second.used, op->name)) {
                p.second.used = relax_over_var(p.second.used, op->name);
                anything_depended_on_loop_var = true;
            }
            if (p.second.loaded.defined() && expr_uses_var(p.second.loaded, op->name)) {
                p.second.loaded = relax_over_var(p.second.loaded, op->name);
                anything_depended_on_loop_var = true;
            }
        }

        if (!anything_depended_on_loop_var) {
            // Adding definitions for .used and .loaded symbols is unnecessary
            // here. We can just use the ones one loop level further out.
            body = body_before;
        } else if (may_emit) {
            inner_unbound_use_of_used_or_loaded_vars = false;
        }
        inner_unbound_use_of_used_or_loaded_vars |= old_inner_unbound_uses;

        // To consider: Could add that the loop has non-zero extent here. That
        // somewhat blurs the lines between bounds inference and skip stages.
        merge_func_info(&old, func_info);
        old.swap(func_info);

        return op->with(op->min, op->max, body);
    }
};

// Just drop the skip stages marker in the IR. Used when we deduce that we don't
// need to run the mutator above.
class StripSkipStagesMarker : public IRMutator {
    using IRMutator::visit;

    Expr visit(const Call *op) override {
        if (op->is_intrinsic(Call::skip_stages_marker)) {
            return 0;
        } else {
            return op;
        }
    }
};

}  // namespace

Stmt skip_stages(const Stmt &stmt,
                 const std::vector<Function> &outputs,
                 const std::vector<std::vector<std::string>> &order,
                 const std::map<std::string, Function> &env) {

    auto run_pass = [&](Stmt stmt) {
        // Each thing we might want to skip gets a unique id, sorted by realization
        // order of the corresponding Func.
        std::map<std::string, size_t> func_id;
        std::vector<std::string> name_for_id(order.size());
        for (size_t i = 0; i < order.size(); i++) {
            // Funcs in a compute_with group get the same id, because you can either
            // skip them all or skip none of them.
            for (const auto &f : order[i]) {
                func_id[f] = i;
            }
            name_for_id[i] = order[i][0];
        }

        // Map any .buffer symbols back to the id of the Func they refer to.
        for (const auto &p : env) {
            for (const auto &buf : p.second.output_buffers()) {
                func_id[buf.name() + ".buffer"] = func_id[p.first];
            }
        }

        // Make a map from Funcs to the first member of any compute_with group they belong to.
        SkipStagesAnalysis analysis(func_id);
        stmt.accept(&analysis);

        if (analysis.conditionally_used_funcs.empty()) {
            // Nothing to do. No Funcs can be skipped. Just strip the skip stages
            // marker.
            return stmt;
        }

        // There may be no calls to the output, which means they'll show up in
        // neither set. Add them to the unconditionally used set so that the mutator
        // knows to skip them.
        for (const Function &f : outputs) {
            analysis.unconditionally_used_funcs.insert(func_id[f.name()]);
        }

        SkipStages skipper(analysis, name_for_id);
        stmt = skipper(stmt);
        stmt = skipper.emit_outermost_defs(stmt);
        return stmt;
    };

    // We want to run this pass starting at the skip stages marker
    return mutate_with(stmt,  //
                       [&](auto *self, const Block *op) {
                           const Evaluate *eval = op->first.as<Evaluate>();
                           const Call *call = eval ? eval->value.as<Call>() : nullptr;
                           if (call && call->is_intrinsic(Call::skip_stages_marker)) {
                               return run_pass(op->rest);
                           } else {
                               return self->visit_base(op);
                           }  //
                       },
                       [&](auto *self, const Evaluate *eval) {
                           // It's technically possible that *nothing*
                           // follows the skip stages marker, if the
                           // pipeline is a no-op, in which case we just drop the marker.
                           if (const Call *call = eval->value.as<Call>();
                               call && call->is_intrinsic(Call::skip_stages_marker)) {
                               return Evaluate::make(0);
                           } else {
                               return self->visit_base(eval);
                           }  //
                       });
}

}  // namespace Internal
}  // namespace Halide
