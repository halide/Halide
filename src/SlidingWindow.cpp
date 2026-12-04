#include "SlidingWindow.h"

#include "Bounds.h"
#include "CSE.h"
#include "Debug.h"
#include "ExprUsesVar.h"
#include "FindCalls.h"
#include "IREquality.h"
#include "IRMutator.h"
#include "IROperator.h"
#include "IRPrinter.h"
#include "Monotonic.h"
#include "Scope.h"
#include "Simplify.h"
#include "Solve.h"
#include "Substitute.h"
#include <algorithm>
#include <list>
#include <set>
#include <utility>

// For each serial loop, sliding window (described in SlidingWindow.h) does
// the following:
//
//   1. Order the Funcs realized around it consumers-first, so that by the time
//      we slide a Func we know how far back its consumers start, and can warm
//      it up in time for them (SlidingWindow::consumers_first).
//   2. Slide each one, rewinding the loop min further as needed
//      (SlidingWindowOnFunctionAndLoop).
//   3. Work out, for every statement in the body, which iteration it starts at,
//      and guard it accordingly (InjectWarmupGuards). Statements don't all
//      share one start: a Func needed by a warming-up Func has to start when
//      that Func does, which is before the real work starts but after the
//      earliest warm-up iteration.

namespace Halide {
namespace Internal {

using std::list;
using std::map;
using std::pair;
using std::set;
using std::string;
using std::vector;

namespace {

class ExpandExpr : public IRMutator {
    using IRMutator::visit;
    const Scope<Expr> &scope;

    Expr visit(const Variable *var) override {
        if (const Expr *expr = scope.find(var->name)) {
            debug(4) << "Fully expanded " << var->name << " -> " << *expr << "\n";
            return *expr;
        } else {
            return var;
        }
    }

public:
    ExpandExpr(const Scope<Expr> &s)
        : scope(s) {
    }
};

// Perform all the substitutions in a scope
Expr expand_expr(const Expr &e, const Scope<Expr> &scope) {
    ExpandExpr ee(scope);
    Expr result = common_subexpression_elimination(ee(e));
    debug(4) << "Expanded " << e << " into " << result << "\n";
    return result;
}

// The level f was told to slide over that this loop or let carries, if any.
const LoopLevel *slides_over(const Function &f, const string &name) {
    for (const LoopLevel &l : f.schedule().slide_levels()) {
        if (l.defined() && !l.is_inlined() && !l.is_root() && l.match(name)) {
            return &l;
        }
    }
    return nullptr;
}

// Loop and let names in the IR are mangled, so error messages use the name
// the schedule used instead.
string slide_level_name(const Function &f, const string &name) {
    const LoopLevel *l = slides_over(f, name);
    return l ? l->to_string() : name;
}

// What sliding window decided to do with one Func over one loop or let. The
// rewrite makes no decisions of its own.
struct SlideDecision {
    string func_name;
    string slide_over;

    // Whether we got as far as looking at this Func's producer.
    bool considered = false;

    // Why we're not sliding, or null if we are.
    const char *rejected = nullptr;

    bool slid() const {
        return considered && rejected == nullptr;
    }

    // Ref-qualified, so that the reference returned can't outlive a temporary.
    SlideDecision &reject(const char *why) & {
        rejected = why;
        return *this;
    }

    // The dimension we slide along.
    string dim;
    int dim_idx = 0;

    // Whether the window moves up (the min increases) or down.
    bool slide_up = true;

    // The region required per iteration, before and after sliding.
    Interval old_bounds, new_bounds;

    // Whether the region after sliding may be empty on some iterations.
    bool may_be_empty = false;

    // If defined, the iteration the loop should rewind to so that the window
    // is warm by the time the real work starts. If undefined, new_bounds
    // instead contains a select that computes the whole region on the first
    // iteration.
    Expr warmup_start;
};

std::ostream &operator<<(std::ostream &s, const SlideDecision &d) {
    if (!d.considered) {
        return s << "Never reached " << d.func_name << "'s producer\n";
    } else if (!d.slid()) {
        return s << "Not sliding " << d.func_name << " over " << d.slide_over
                 << " because " << d.rejected << "\n";
    }
    s << "Sliding " << d.func_name << "." << d.dim << " over " << d.slide_over
      << (d.slide_up ? " upwards\n" : " downwards\n")
      << "  Region required per iteration: [" << d.old_bounds.min << ", "
      << d.old_bounds.max << "]\n"
      << "  Shrunk to:                     [" << d.new_bounds.min << ", "
      << d.new_bounds.max << "]\n";
    if (d.warmup_start.defined()) {
        s << "  Rewinding the loop to: " << d.warmup_start << "\n";
    } else {
        s << "  Warming up on the first iteration instead of rewinding\n";
    }
    return s;
}

// Perform sliding window optimization for a function over a particular serial
// for loop, or a let inside it. Rewrites the lets that give the region
// required of the func to only cover the sliver newly required this iteration.
class SlidingWindowOnFunctionAndLoop : public IRMutator {
    Function func;
    string loop_var;
    // The value of loop_var at the first iteration anything consumes this
    // func, which is earlier than the loop min if a consumer is warming up.
    Expr loop_min;
    Expr loop_max;
    // How much loop_var advances per iteration of the loop.
    Expr stride;
    // Rewinding an unrolled loop must leave it with a constant extent.
    bool unrolled;
    // For each dimension of func's storage already slid, what it slid over.
    map<int, string> &slid_dimensions;
    Scope<Expr> scope;
    Scope<Interval> &bounds_scope;

    // Funcs that warm up on the first iteration of the loop compute everything
    // they require on it. These are the lets they rewrote, as their new value
    // and the value they had before, and the lets whose values differ on that
    // iteration because of them, expanded.
    map<string, pair<Expr, Expr>> &first_iteration_values;
    Scope<Expr> first_iteration_scope;

    // Whether loop_var is the variable of the loop whose body we're
    // mutating, rather than a let inside it.
    bool over_loop;

    // The loops loop_var is built from.
    Scope<> loops_building_var;

    // Whether we're inside the definition of loop_var.
    bool var_in_scope;

    // For loops strictly between the loop being slid over and the current
    // node (not including the loop being slid over itself).
    Scope<> enclosing_loops;

    // How many of those have an extent that isn't a constant.
    int enclosing_unbounded_loops = 0;

    map<string, Expr> replacements;

    // The lets that sliding a consumer over an enclosing loop later may
    // rewrite or change the value of: other Funcs' lets outside their produce
    // nodes that get expanded, and lets computed from them.
    Scope<> may_be_rewritten;
    // The Funcs whose produce nodes we're inside, including around the loop.
    vector<string> producing;

    // The dimensions slid before the first copy of the producer was reached,
    // and whether a later copy wanted a different slide.
    map<int, string> slid_before;
    bool copies_disagree = false;

    static bool same_expr(const Expr &a, const Expr &b) {
        return a.defined() == b.defined() && (!a.defined() || equal(a, b));
    }

    static bool same_decision(const SlideDecision &a, const SlideDecision &b) {
        if (a.slid() != b.slid()) {
            return false;
        }
        return !a.slid() ||
               (a.dim_idx == b.dim_idx &&
                a.slide_up == b.slide_up &&
                same_expr(a.old_bounds.min, b.old_bounds.min) &&
                same_expr(a.old_bounds.max, b.old_bounds.max) &&
                same_expr(a.new_bounds.min, b.new_bounds.min) &&
                same_expr(a.new_bounds.max, b.new_bounds.max) &&
                same_expr(a.warmup_start, b.warmup_start));
    }

    // Bounds inference emits a .min/.max let per enclosing loop level, and a
    // consumer staged at an outer level reads the outer one, so every one of
    // them enclosing the producer gets rewritten. Lets in sibling subtrees
    // must not be.
    vector<const LetStmt *> let_stack;
    set<const LetStmt *> producer_let_ancestors;

    // The loops (and the let slid over) we're inside of, with their bounds,
    // and how many of them enclose each let. An outer declaration has to bound
    // the replacement over the ones in between.
    vector<pair<string, Interval>> loop_bounds_stack;
    map<const LetStmt *, size_t> let_loop_depth;
    vector<pair<string, Interval>> producer_loop_bounds;

    // Likewise every name bound, because a replacement mentioning one from
    // further in can't be used at an outer declaration at all.
    vector<string> binding_stack;
    map<const LetStmt *, size_t> let_binding_depth;
    vector<string> producer_bindings;

    using IRMutator::visit;

    // Check if the dimension at index 'dim_idx' is always pure (i.e. equal to 'dim')
    // in the definition (including in its specializations)
    bool is_dim_always_pure(const Definition &def, const string &dim, int dim_idx) {
        const Variable *var = def.args()[dim_idx].as<Variable>();
        if ((!var) || (var->name != dim)) {
            return false;
        }

        for (const auto &s : def.specializations()) {
            bool pure = is_dim_always_pure(s.definition, dim, dim_idx);
            if (!pure) {
                return false;
            }
        }
        return true;
    }

    // Decide what to do with this producer, using only the scopes gathered on
    // the way in. Makes no changes to the IR.
    SlideDecision plan_slide() {
        SlideDecision result;
        result.func_name = decision.func_name;
        result.slide_over = decision.slide_over;
        result.considered = true;

        // We're interested in the case where exactly one of the dimensions of
        // the buffer has a min/extent that depends on the loop_var.
        string dim;
        int dim_idx = 0;
        Expr min_required, max_required;
        // The same, on the first iteration.
        Expr first_min_required, first_max_required;

        debug(3) << "Considering sliding " << func.name()
                 << " along loop variable " << loop_var << "\n"
                 << "Region provided:\n";

        string prefix = func.name() + ".s" + std::to_string(func.updates().size()) + ".";
        const std::vector<string> func_args = func.args();
        for (int i = 0; i < func.dimensions(); i++) {
            // Look up the region required of this function's last stage
            string var = prefix + func_args[i];
            // Nothing consumes the func before the loop min.
            vector<Expr> consumed = {simplify(loop_min <= Variable::make(Int(32), loop_var))};
            auto required = [&](const string &n, const Scope<Expr> &s) {
                const Expr *e = s.find(n);
                if (!e) {
                    e = scope.find(n);
                }
                Expr v = e ? *e : Variable::make(Int(32), n);
                return simplify(expand_expr(v, scope), bounds_scope, Scope<ModulusRemainder>(), consumed);
            };
            Expr min_req = required(var + ".min", scope);
            Expr max_req = required(var + ".max", scope);
            Expr first_min_req = required(var + ".min", first_iteration_scope);
            Expr first_max_req = required(var + ".max", first_iteration_scope);

            debug(3) << func_args[i] << ":" << min_req << ", " << max_req << "\n";
            if (expr_uses_var(min_req, loop_var) ||
                expr_uses_var(max_req, loop_var)) {
                if (!dim.empty()) {
                    dim = "";
                    min_required = Expr();
                    max_required = Expr();
                    first_min_required = Expr();
                    first_max_required = Expr();
                    break;
                } else {
                    dim = func_args[i];
                    dim_idx = i;
                    min_required = min_req;
                    max_required = max_req;
                    first_min_required = first_min_req;
                    first_max_required = first_max_req;
                }
            } else if (!min_required.defined() &&
                       i == func.dimensions() - 1 &&
                       is_pure(min_req) &&
                       is_pure(max_req)) {
                // The footprint doesn't depend on the loop var. Just compute
                // everything on the first loop iteration.
                dim = func_args[i];
                dim_idx = i;
                min_required = min_req;
                max_required = max_req;
                first_min_required = first_min_req;
                first_max_required = first_max_req;
            }
        }

        if (!dim.empty() && slid_dimensions.count(dim_idx)) {
            // The window can only advance along a dimension once, so one of
            // the two would be silently dropped.
            user_assert(func.schedule().slide_levels().empty())
                << "Func " << func.name() << " was told to slide over both "
                << slide_level_name(func, slid_dimensions[dim_idx]) << " and "
                << slide_level_name(func, loop_var) << ", but both of those move "
                << "the same dimension (" << dim << ") of " << func.name()
                << ", so the window would have to advance along it twice. Slide "
                << "over dimensions that move different dimensions of "
                << func.name() << ".\n";
            return result.reject("this dimension has already been slid over");
        }
        if (func.schedule().memory_type() == MemoryType::Register &&
            enclosing_unbounded_loops > 0) {
            // The window would have to hold everything those loops sweep
            // through.
            return result.reject("a window in registers can't span a loop of "
                                 "non-constant extent inside the one slid over");
        }
        if (!min_required.defined()) {
            return result.reject("more than one dimension depends on the loop var");
        }

        if (expr_uses_vars(min_required, loops_building_var) ||
            expr_uses_vars(max_required, loops_building_var)) {
            return result.reject("the region required depends on the loops the "
                                 "dimension is built from, not just the dimension");
        }

        // If the function is not pure in the given dimension, give up. We also
        // need to make sure that it is pure in all the specializations
        for (const Definition &def : func.updates()) {
            if (!is_dim_always_pure(def, dim, dim_idx)) {
                return result.reject("the function scatters along the related axis");
            }
        }

        result.dim = dim;
        result.dim_idx = dim_idx;
        result.old_bounds = Interval(min_required, max_required);

        Monotonic monotonic_min = is_monotonic(min_required, loop_var);
        Monotonic monotonic_max = is_monotonic(max_required, loop_var);
        bool can_slide_up = (monotonic_min == Monotonic::Increasing ||
                             monotonic_min == Monotonic::Constant);
        bool can_slide_down = (monotonic_max == Monotonic::Decreasing ||
                               monotonic_max == Monotonic::Constant);

        if (!can_slide_up && !can_slide_down) {
            return result.reject("the region required doesn't move monotonically");
        }
        result.slide_up = can_slide_up;

        Expr loop_var_expr = Variable::make(Int(32), loop_var);
        Expr prev_max_plus_one = substitute(loop_var, loop_var_expr - 1, max_required) + 1;
        Expr prev_min_minus_one = substitute(loop_var, loop_var_expr - 1, min_required) - 1;

        if (can_prove(min_required >= prev_max_plus_one) ||
            can_prove(max_required <= prev_min_minus_one)) {
            return result.reject("adjacent iterations require disjoint regions");
        }

        // The region newly required this iteration, assuming the previous
        // iteration has already run.
        Expr new_min, new_max;
        if (can_slide_up) {
            new_min = prev_max_plus_one;
            new_max = max_required;
        } else {
            new_min = min_required;
            new_max = prev_min_minus_one;
        }

        // Find the iteration at which the producer starts: the last one at
        // which what's new reaches back to the region required at the loop
        // min, provided it isn't empty. Every iteration before it would
        // compute nothing, so the loop has to start no later than it, and
        // from it on every iteration has a previous iteration.
        string new_loop_min_name = unique_name('x');
        Expr new_loop_min_var = Variable::make(Int(32), new_loop_min_name);
        Expr new_min_at_new_loop_min = substitute(loop_var, new_loop_min_var, new_min);
        Expr new_max_at_new_loop_min = substitute(loop_var, new_loop_min_var, new_max);
        Expr new_loop_min_eq;
        if (can_slide_up) {
            Expr min_required_at_loop_min = substitute(loop_var, loop_min, min_required);
            new_loop_min_eq = (new_min_at_new_loop_min <= min_required_at_loop_min &&
                               new_max_at_new_loop_min >= new_min_at_new_loop_min);
        } else {
            Expr max_required_at_loop_min = substitute(loop_var, loop_min, max_required);
            new_loop_min_eq = (new_max_at_new_loop_min >= max_required_at_loop_min &&
                               new_min_at_new_loop_min <= new_max_at_new_loop_min);
        }
        // Try to solve the equation.
        new_loop_min_eq = simplify(new_loop_min_eq);
        Interval solve_result = solve_for_inner_interval(new_loop_min_eq, new_loop_min_name);
        // The constraints hold everywhere in the interval the solver returns,
        // which is empty if they can't all be met.
        bool solved = (solve_result.has_upper_bound() &&
                       (!solve_result.has_lower_bound() ||
                        can_prove(solve_result.min <= solve_result.max, bounds_scope)));
        // The producer doesn't run before the warm-up start, and from there
        // on each iteration computes only what's new, so its bounds don't
        // depend on where the loop starts. That only works if what's new at
        // the warm-up start doesn't reach past what's required at the loop
        // min, and stays that way as the loop advances.
        Expr warmup_start = solved ? simplify(solve_result.max) : Expr();
        auto starts_in_bounds = [&]() {
            Expr new_bound = can_slide_up ? new_min : new_max;
            Expr required = can_slide_up ? min_required : max_required;
            Monotonic m = is_monotonic(new_bound, loop_var);
            if (m != Monotonic::Constant &&
                m != (can_slide_up ? Monotonic::Increasing : Monotonic::Decreasing)) {
                return false;
            }
            // The iteration that reaches the start mustn't first take
            // loop_var through values before it.
            if (!can_prove((warmup_start - loop_min) % stride == 0, bounds_scope)) {
                return false;
            }
            Expr at_start = substitute(loop_var, warmup_start, new_bound);
            Expr at_loop_min = substitute(loop_var, loop_min, required);
            return can_prove(can_slide_up ? at_start >= at_loop_min : at_start <= at_loop_min,
                             bounds_scope);
        };
        // The loop gets rewound to the warm-up start, outside everything bound
        // inside it.
        Scope<> bound_inside;
        for (const string &n : binding_stack) {
            bound_inside.push(n);
        }
        if (solved &&
            !expr_uses_vars(solve_result.max, bound_inside) &&
            (!unrolled || is_const(simplify(loop_min - solve_result.max))) &&
            starts_in_bounds()) {
            result.warmup_start = warmup_start;
        } else {
            // We couldn't find a suitable new loop min, so we can't assume
            // every iteration has a previous iteration. The first iteration
            // will warm up the loop instead.
            Expr need_explicit_warmup = loop_var_expr <= loop_min;
            // The loop a let is slid at contains the producer's loop, which
            // only collapses once the warm-up is peeled off, so
            // likely_if_innermost would never fire.
            auto mark = [&](const Expr &e) {
                return over_loop ? likely_if_innermost(e) : likely(e);
            };
            if (can_slide_up) {
                new_min = select(need_explicit_warmup, first_min_required, mark(new_min));
            } else {
                new_max = select(need_explicit_warmup, first_max_required, mark(new_max));
            }
        }

        result.new_bounds = Interval(simplify(new_min), simplify(new_max));
        result.may_be_empty = !can_prove(result.new_bounds.min <= result.new_bounds.max,
                                         bounds_scope);
        return result;
    }

    // Rewrite the producer to compute only the newly-required region. Makes no
    // decisions; everything it needs is in the decision.
    Stmt apply_slide(const ProducerConsumer *op) {
        string prefix = func.name() + ".s" + std::to_string(func.updates().size()) + ".";
        const string &dim = decision.dim;

        replacements.clear();
        producer_let_ancestors.clear();
        // If the end that isn't slid depends on lets that may later be
        // rewritten, replace it too, because the window each iteration has to
        // pick up where the previous one left off. Likewise if the loop gets
        // rewound, because the bounds were simplified assuming the loop var is
        // at least the loop min, which isn't so on the warm-up iterations.
        string min_name = prefix + dim + ".min", max_name = prefix + dim + ".max";
        bool rewound = decision.warmup_start.defined();
        if (decision.slide_up || rewound || may_be_rewritten.contains(min_name)) {
            replacements[min_name] = decision.new_bounds.min;
        }
        if (!decision.slide_up || rewound || may_be_rewritten.contains(max_name)) {
            replacements[max_name] = decision.new_bounds.max;
        }

        for (size_t i = 0; i < func.updates().size(); i++) {
            string n = func.name() + ".s" + std::to_string(i) + "." + dim;
            replacements[n + ".min"] = Variable::make(Int(32), prefix + dim + ".min");
            replacements[n + ".max"] = Variable::make(Int(32), prefix + dim + ".max");
        }
        producer_let_ancestors.insert(let_stack.begin(), let_stack.end());
        producer_loop_bounds = loop_bounds_stack;
        producer_bindings = binding_stack;

        // The lets that define the bounds required get rewritten on the way
        // back out (see visit(LetStmt)). Additionally, expand the bounds
        // required of the last stage to cover values produced by earlier
        // stages, because e.g. an intermediate stage may be unrolled,
        // expanding its bounds provided.
        Stmt result = op;
        if (!func.updates().empty()) {
            Box b = box_provided(op->body, func.name());
            if (decision.slide_up) {
                string n = prefix + dim + ".min";
                Expr var = Variable::make(Int(32), n);
                result = LetStmt::make(n, min(var, b[decision.dim_idx].min), result);
            } else {
                string n = prefix + dim + ".max";
                Expr var = Variable::make(Int(32), n);
                result = LetStmt::make(n, max(var, b[decision.dim_idx].max), result);
            }
        }
        return result;
    }

    Stmt visit(const ProducerConsumer *op) override {
        if (!(op->is_producer && op->name == func.name())) {
            if (!op->is_producer) {
                return IRMutator::visit(op);
            }
            producing.push_back(op->name);
            Stmt s = IRMutator::visit(op);
            producing.pop_back();
            return s;
        }
        // Schedules computing a Func outside the loops a slide's dimension is
        // built from are rejected before lowering.
        internal_assert(var_in_scope) << func.name() << " is computed outside "
                                      << loop_var << "\n";

        // The producer appears once per specialization of anything enclosing
        // it. Each copy is planned against the dimensions slid before any of
        // them were, and they have to agree, because the loop can only be
        // rewound one way.
        if (decision.considered) {
            map<int, string> slid_after = slid_dimensions;
            slid_dimensions = slid_before;
            SlideDecision again = plan_slide();
            slid_dimensions = slid_after;
            if (!same_decision(again, decision)) {
                copies_disagree = true;
                return op;
            }
        } else {
            slid_before = slid_dimensions;
            decision = plan_slide();
            debug(2) << decision;
        }

        if (!decision.slid()) {
            return op;
        }
        slid_dimensions[decision.dim_idx] = loop_var;

        return apply_slide(op);
    }

    Stmt visit(const For *op) override {
        // It's not safe to enter an inner loop whose bounds depend on
        // the var we're sliding over.
        Expr min = expand_expr(op->min, scope);
        Expr max = expand_expr(op->max, scope);
        ScopedBinding<> bind(enclosing_loops, op->name);
        ScopedBinding<> bind_building(!var_in_scope, loops_building_var, op->name);
        // The loops loop_var is built from bound it.
        Interval loop_bounds;
        if (!var_in_scope) {
            loop_bounds = Interval(bounds_of_expr_in_scope(op->min, bounds_scope).min,
                                   bounds_of_expr_in_scope(op->max, bounds_scope).max);
        }
        ScopedBinding<Interval> bind_bounds(!var_in_scope, bounds_scope, op->name, loop_bounds);
        if (equal(min, max)) {
            // Just treat it like a let
            Stmt s = LetStmt::make(op->name, min, op->body);
            s = mutate(s);
            // Unpack it back into the for
            const LetStmt *l = s.as<LetStmt>();
            internal_assert(l);
            return op->with(op->min, op->max, l->body);
        } else if (is_monotonic(min, loop_var) != Monotonic::Constant ||
                   is_monotonic(max, loop_var) != Monotonic::Constant) {
            debug(3) << "Not entering loop over " << op->name
                     << " because the bounds depend on the var we're sliding over: "
                     << min << ", " << max << "\n";
            return op;
        } else if (var_in_scope &&
                   (expr_uses_vars(op->min, may_be_rewritten) ||
                    expr_uses_vars(op->max, may_be_rewritten))) {
            // A window baked from this loop's bounds would go stale.
            debug(3) << "Not entering loop over " << op->name
                     << " because sliding a consumer over an enclosing loop later "
                     << "may rewrite its bounds: " << min << ", " << max << "\n";
            return op;
        } else {
            bool unbounded = !is_const(simplify(max - min));
            ScopedValue<int> bind_count(enclosing_unbounded_loops,
                                        enclosing_unbounded_loops + unbounded);
            loop_bounds_stack.emplace_back(op->name, Interval(min, max));
            binding_stack.push_back(op->name);
            Stmt s = IRMutator::visit(op);
            binding_stack.pop_back();
            loop_bounds_stack.pop_back();
            return s;
        }
    }

    // The replacement describes the region required at the producer, so to
    // use it at an outer declaration, bound it over the loops in between.
    // Returns an undefined Expr if that can't be done, in which case the
    // declaration is left alone.
    Expr bound_over_inner_loops(const Expr &replacement, const string &let_name,
                                size_t loop_depth, size_t binding_depth) {
        Expr result = replacement;
        if (loop_depth < producer_loop_bounds.size()) {
            // Only the loops in between. Widening over the loop slid over too
            // would give the whole walk.
            Scope<Interval> inner;
            for (size_t i = loop_depth; i < producer_loop_bounds.size(); i++) {
                inner.push(producer_loop_bounds[i].first, producer_loop_bounds[i].second);
            }
            Interval b = bounds_of_expr_in_scope(replacement, inner);
            if (ends_with(let_name, ".min")) {
                result = b.has_lower_bound() ? b.min : Expr();
            } else {
                result = b.has_upper_bound() ? b.max : Expr();
            }
            if (!result.defined()) {
                return result;
            }
            result = simplify(result);
        }

        // Anything else bound between here and the producer isn't in scope.
        Scope<> inner_names;
        for (size_t i = binding_depth; i < producer_bindings.size(); i++) {
            inner_names.push(producer_bindings[i]);
        }
        if (expr_uses_vars(result, inner_names)) {
            return Expr();
        }
        return result;
    }

    Stmt visit(const LetStmt *op) override {
        if (op->name == loop_var) {
            // Keep the let we're sliding over opaque, so that the region
            // required is written in terms of it.
            Interval b = bounds_of_expr_in_scope(op->value, bounds_scope);
            if (b.has_lower_bound()) {
                b.min = simplify(b.min);
            }
            if (b.has_upper_bound()) {
                b.max = simplify(b.max);
            }
            ScopedBinding<Interval> bind_bounds(bounds_scope, op->name, b);
            ScopedValue<bool> bind_in_scope(var_in_scope, true);
            Scope<Interval> inner;
            for (const auto &l : loop_bounds_stack) {
                inner.push(l.first, l.second);
            }
            loop_bounds_stack.emplace_back(
                op->name, bounds_of_expr_in_scope(expand_expr(op->value, scope), inner));
            binding_stack.push_back(op->name);
            Stmt new_body = mutate(op->body);
            binding_stack.pop_back();
            loop_bounds_stack.pop_back();
            return op->with(op->value, new_body);
        }

        ScopedBinding<Interval> bind_bounds(bounds_scope, op->name,
                                            bounds_of_expr_in_scope(op->value, bounds_scope));
        // Other Funcs' lets that don't vary with the loops stay symbolic,
        // because sliding a consumer over an enclosing loop later may rewrite
        // them.
        Expr expanded = simplify(expand_expr(op->value, scope), bounds_scope);
        bool expand = (starts_with(op->name, func.name() + ".") ||
                       expr_uses_var(expanded, loop_var) ||
                       expr_uses_vars(expanded, enclosing_loops));
        ScopedBinding<Expr> bind(expand, scope, op->name, expanded);
        bool own = starts_with(op->name, func.name() + ".");
        for (const string &p : producing) {
            own = own || starts_with(op->name, p + ".");
        }
        ScopedBinding<> bind_rewritable(
            (expand && !own) || expr_uses_vars(op->value, may_be_rewritten),
            may_be_rewritten, op->name);
        // An enclosing let of the same name isn't the one that was rewritten.
        auto first_value = first_iteration_values.find(op->name);
        bool rewritten = (first_value != first_iteration_values.end() &&
                          first_value->second.first.same_as(op->value));
        bool differs_on_first = rewritten || expr_uses_vars(op->value, first_iteration_scope);
        ScopedBinding<Expr> bind_first(
            differs_on_first, first_iteration_scope, op->name,
            differs_on_first ?
                expand_expr(rewritten ? first_value->second.second : op->value,
                            first_iteration_scope) :
                Expr());

        let_stack.push_back(op);
        let_loop_depth[op] = loop_bounds_stack.size();
        let_binding_depth[op] = binding_stack.size();
        binding_stack.push_back(op->name);
        Stmt new_body = mutate(op->body);
        binding_stack.pop_back();
        let_stack.pop_back();

        Expr value = op->value;

        map<string, Expr>::iterator iter = replacements.find(op->name);
        if (iter != replacements.end() && producer_let_ancestors.count(op)) {
            Expr replacement = bound_over_inner_loops(iter->second, op->name,
                                                      let_loop_depth[op],
                                                      let_binding_depth[op]);
            if (replacement.defined()) {
                if (!decision.warmup_start.defined()) {
                    first_iteration_values[op->name] = {replacement, op->value};
                }
                value = replacement;
            }
        }

        return op->with(value, new_body);
    }

public:
    // Slide over v, which runs from v_min to v_max. It is either the variable
    // of the loop whose body we mutate, or a let inside it, in which case
    // outer_loop names that loop.
    SlidingWindowOnFunctionAndLoop(Function f, string v, Expr v_min, Expr v_max,
                                   Expr stride, bool unrolled,
                                   map<int, string> &slid_dimensions,
                                   Scope<Interval> &bounds_scope,
                                   map<string, pair<Expr, Expr>> &first_iteration_values,
                                   const string &outer_loop, vector<string> producing)
        : func(std::move(f)), loop_var(std::move(v)), loop_min(std::move(v_min)),
          loop_max(std::move(v_max)), stride(std::move(stride)), unrolled(unrolled),
          slid_dimensions(slid_dimensions), bounds_scope(bounds_scope),
          first_iteration_values(first_iteration_values), over_loop(outer_loop.empty()),
          var_in_scope(outer_loop.empty()), producing(std::move(producing)) {
        if (!over_loop) {
            loops_building_var.push(outer_loop);
        }
        decision.func_name = func.name();
        decision.slide_over = loop_var;
    }

    // What we decided to do, filled in when we reach the producer.
    SlideDecision decision;

    Stmt operator()(const Stmt &s) {
        map<int, string> slid_on_entry = slid_dimensions;
        Stmt result = mutate(s);
        if (copies_disagree) {
            slid_dimensions = slid_on_entry;
            decision.reject("specializations of something it's computed in need different windows");
            debug(2) << decision;
            return s;
        }
        return result;
    }
};

// Which Funcs a Func's production depends on, transitively.
class FuncDependencies {
    const map<string, Function> &env;
    map<string, map<string, Function>> cache;

public:
    FuncDependencies(const map<string, Function> &env)
        : env(env) {
    }

    // Does producing b require a?
    bool depends_on(const string &a, const string &b) {
        auto cached = cache.find(b);
        if (cached == cache.end()) {
            auto f = env.find(b);
            internal_assert(f != env.end()) << "Not in the environment: " << b << "\n";
            cached = cache.emplace(b, find_transitive_calls(f->second)).first;
        }
        return cached->second.count(a) != 0;
    }

    // Does b call a, either directly or through Funcs inlined into it?
    bool calls(const string &a, const string &b) {
        auto cached = direct_cache.find(b);
        if (cached == direct_cache.end()) {
            set<string> called;
            vector<string> pending = {b};
            while (!pending.empty()) {
                auto f = env.find(pending.back());
                pending.pop_back();
                internal_assert(f != env.end());
                for (const auto &c : find_direct_calls(f->second)) {
                    if (called.insert(c.first).second &&
                        c.second.schedule().compute_level().is_inlined()) {
                        pending.push_back(c.first);
                    }
                }
            }
            cached = direct_cache.emplace(b, std::move(called)).first;
        }
        return cached->second.count(a) != 0;
    }

    // The iteration from which a is consumed, given the iteration each
    // warming-up producer starts at: whichever of those that need a starts
    // first, or the original loop min if anything else calls it.
    Expr consumed_from(const string &a, const map<string, Expr> &warmup_starts,
                       const Expr &orig_loop_min) {
        Expr start;
        for (const auto &w : warmup_starts) {
            if (w.first != a && depends_on(a, w.first)) {
                start = start.defined() ? simplify(min(start, w.second)) : w.second;
            }
        }
        for (const auto &f : env) {
            if (f.first != a && !warmup_starts.count(f.first) &&
                !f.second.schedule().compute_level().is_inlined() && calls(a, f.first)) {
                return start.defined() ? simplify(min(start, orig_loop_min)) : orig_loop_min;
            }
        }
        return start.defined() ? start : orig_loop_min;
    }

private:
    map<string, set<string>> direct_cache;
};

// Some producers slide by rewinding the start of the loop, so that the
// iterations before the original loop min warm up their window. Every
// statement in the body then needs to say which iteration it starts at:
//
// - A warming-up producer starts at the iteration it rewound the loop to. Its
//   bounds are empty before that anyway, but the guard lets later passes see
//   that every iteration it does run computes the full window step.
//
// - Anything a warming-up producer consumes has to be ready in time for it, so
//   it starts when that producer starts. Not earlier: it may be warming up a
//   window of its own over some enclosing loop, and running it extra times
//   would corrupt that.
//
// - Everything else is real work, and starts at the original loop min.
class InjectWarmupGuards : public IRMutator {
    // For each func that rewound the loop, the iteration it starts at.
    const map<string, Expr> &warmup_starts;
    const string &loop_var;
    // The loop min before anything rewound it.
    const Expr &orig_loop_min;
    FuncDependencies &deps;
    // Whether to use likely_if_innermost rather than likely. If a Func slid
    // over a let inside the loop, the loop contains producer loops that only
    // collapse once the warm-up is peeled off, so the loop never looks
    // innermost.
    bool innermost;

    // Memoized, because answering the question requires a traversal.
    map<string, Expr> start_cache;

    Expr start_of(const string &func) {
        auto cached = start_cache.find(func);
        if (cached != start_cache.end()) {
            return cached->second;
        }
        auto w = warmup_starts.find(func);
        Expr start = w != warmup_starts.end() ?
                         w->second :
                         deps.consumed_from(func, warmup_starts, orig_loop_min);
        start_cache[func] = start;
        return start;
    }

    // The func a profiler box declaration describes, if e is one. It runs when
    // that func's producer does.
    static const Call *declared_box(const Expr &e) {
        return Call::as_intrinsic(e, {Call::declare_box_required_at_production,
                                      Call::declare_box_required_at_realization,
                                      Call::declare_box_required_inwards,
                                      Call::declare_box_touched});
    }

    static string box_func(const Call *c) {
        if (const StringImm *s = c->args[0].as<StringImm>()) {
            return s->value;
        }
        const Variable *v = c->args[0].as<Variable>();
        internal_assert(v) << Expr(c) << "\n";
        return v->name;
    }

    // The iteration at which the statements we're currently looking at run,
    // if nothing inside them says otherwise.
    Expr current_start;

    // Does every producer in this Stmt start at current_start? If not, we
    // need to descend and guard them separately.
    bool has_common_start(const Stmt &s) {
        bool common = true;
        auto check = [&](const string &func) {
            common = common && equal(start_of(func), current_start);
        };
        visit_with(
            s,
            [&](auto *self, const ProducerConsumer *op) {
                if (op->is_producer) {
                    check(op->name);
                }
                self->visit_base(op);
            },
            [&](auto *self, const Evaluate *op) {
                if (const Call *c = declared_box(op->value)) {
                    check(box_func(c));
                }
            });
        return common;
    }

    Stmt wrap(const Stmt &s) {
        Expr cond = current_start <= Variable::make(Int(32), loop_var);
        Expr guard = innermost ? likely_if_innermost(cond) : likely(cond);
        debug(3) << "Guarding body " << guard << "\n";
        return IfThenElse::make(guard, s);
    }

    using IRMutator::visit;

    Stmt visit(const ProducerConsumer *op) override {
        if (!op->is_producer) {
            // Recurse rather than wrapping, so that any synchronization
            // attached to a consume node stays outside the guard.
            return IRMutator::visit(op);
        }
        // Anything computed inside this producer is an input to it, so by
        // default it runs when this producer does.
        ScopedValue<Expr> bind(current_start, start_of(op->name));
        return has_common_start(op->body) ? wrap(op) : IRMutator::visit(op);
    }

    Stmt visit(const For *op) override {
        return has_common_start(op) ? wrap(op) : IRMutator::visit(op);
    }

    Stmt visit(const IfThenElse *op) override {
        return has_common_start(op) ? wrap(op) : IRMutator::visit(op);
    }

    Stmt visit(const LetStmt *op) override {
        return has_common_start(op) ? wrap(op) : IRMutator::visit(op);
    }

    Stmt visit(const Provide *op) override {
        return wrap(op);
    }

    Stmt visit(const Evaluate *op) override {
        if (const Call *c = declared_box(op->value)) {
            ScopedValue<Expr> bind(current_start, start_of(box_func(c)));
            return wrap(op);
        }
        // Sliding window markers are notes to storage folding, not work. An
        // end trace event runs whenever its begin event, which is in the
        // value of an enclosing let, does.
        bool is_trace = false;
        visit_with(op->value, [&](auto *self, const Call *c) {
            is_trace |= c->name == Call::trace;
            self->visit_base(c);
        });
        if (is_trace || Call::as_intrinsic(op->value, {Call::sliding_window_marker})) {
            return op;
        }
        return wrap(op);
    }

public:
    InjectWarmupGuards(const map<string, Expr> &warmup_starts, const string &loop_var,
                       const Expr &orig_loop_min, FuncDependencies &deps,
                       bool innermost)
        : warmup_starts(warmup_starts), loop_var(loop_var),
          orig_loop_min(orig_loop_min), deps(deps), innermost(innermost),
          current_start(orig_loop_min) {
    }
};
// Bounds inferred from an empty region needn't lie within the region they
// were inferred from, e.g. those of a non-monotonic index into a producer. So
// inside a loop over which some Func's region may become empty, the regions
// of other Funcs computed from it are clamped to their declarations enclosing
// the loop, which are what their producers outside the loop provide.
class ClampToEnclosingRegions : public IRMutator {
    const set<string> &may_be_empty;
    const Scope<Expr> &enclosing;
    // Whether each let in scope depends on a region that may be empty. Inner
    // loops redefine the slid lets, which then depend on it no longer.
    Scope<bool> depends_on_empty;

    using IRMutator::visit;

    bool uses_empty(const Expr &e) {
        bool result = false;
        visit_with(e.get(), [&](auto *self, const Variable *v) {
            if (const bool *d = depends_on_empty.find(v->name)) {
                result |= *d;
            }
        });
        return result;
    }

    Stmt visit(const LetStmt *op) override {
        bool seed = may_be_empty.count(op->name) && !depends_on_empty.contains(op->name);
        bool depends = seed || uses_empty(op->value);
        ScopedBinding<bool> bind(depends_on_empty, op->name, depends);
        Stmt body = mutate(op->body);
        Expr value = op->value;
        bool is_min = ends_with(op->name, ".min");
        if (depends && !seed && (is_min || ends_with(op->name, ".max")) &&
            enclosing.contains(op->name)) {
            string alias = op->name + ".enclosing";
            aliases.insert(op->name);
            Expr outer = Variable::make(op->value.type(), alias);
            value = is_min ? max(value, outer) : min(value, outer);
        }
        return op->with(value, body);
    }

public:
    // The lets clamped, which must be aliased as <name>.enclosing at the top
    // of the loop body.
    set<string> aliases;

    ClampToEnclosingRegions(const set<string> &may_be_empty, const Scope<Expr> &enclosing)
        : may_be_empty(may_be_empty), enclosing(enclosing) {
    }
};

// Update the loop variable referenced by prefetch directives.
class SubstitutePrefetchVar : public IRMutator {
    const string &old_var;
    const string &new_var;

    using IRMutator::visit;

    Stmt visit(const Prefetch *op) override {
        Stmt new_body = mutate(op->body);
        if (op->prefetch.at == old_var || op->prefetch.from == old_var) {
            PrefetchDirective p = op->prefetch;
            if (op->prefetch.at == old_var) {
                p.at = new_var;
            }
            if (op->prefetch.from == old_var) {
                p.from = new_var;
            }
            return Prefetch::make(op->name, op->types, op->bounds, p, op->condition, std::move(new_body));
        } else {
            return op->with(op->bounds, op->condition, new_body);
        }
    }

public:
    SubstitutePrefetchVar(const string &old_var, const string &new_var)
        : old_var(old_var), new_var(new_var) {
    }
};

// A let a Func was told to slide over, found in the body of a loop. A split
// Var has no loop of its own, but it still has a let.
struct SlideLet {
    string name;
    // Its value, and the loops between the loop and it (outermost first) with
    // their bounds, all written in terms of names in scope at the loop.
    Expr value;
    vector<pair<string, Interval>> loops;
};

// Find the lets inside a Stmt that a Func was told to slide over, and that
// enclose its producer.
class FindSlideLets : public IRVisitor {
    const Function &func;
    Scope<Expr> lets;
    vector<pair<string, Interval>> loops;

    using IRVisitor::visit;

    void visit(const For *op) override {
        loops.emplace_back(op->name, Interval(expand_expr(op->min, lets),
                                              expand_expr(op->max, lets)));
        op->body.accept(this);
        loops.pop_back();
    }

    void visit(const LetStmt *op) override {
        Expr value = expand_expr(op->value, lets);
        if (slides_over(func, op->name)) {
            bool contains_producer = false;
            visit_with(op->body, [&](auto *self, const ProducerConsumer *pc) {
                contains_producer |= pc->is_producer && pc->name == func.name();
                self->visit_base(pc);
            });
            if (contains_producer) {
                result.push_back({op->name, value, loops});
            }
        }
        ScopedBinding<Expr> bind(lets, op->name, value);
        op->body.accept(this);
    }

    void visit(const ProducerConsumer *op) override {
        if (!(op->is_producer && op->name == func.name())) {
            IRVisitor::visit(op);
        }
    }

public:
    vector<SlideLet> result;

    FindSlideLets(const Function &func)
        : func(func) {
    }
};

// Something a Func slides over at a particular serial loop: that loop's
// variable, or a let inside it built from that loop and some loops inside it.
// The window advances by one each time it does, and warms up by prepending
// iterations to the loop.
struct SlideTarget {
    string var;
    // Its value and the loops between the loop and it, as found by
    // FindSlideLets. For the loop itself, that's just the loop variable.
    Expr value;
    vector<pair<string, Interval>> inner_loops;
    // How much one iteration of the loop advances var.
    Expr stride = 1;

    bool is_loop() const {
        const Variable *v = value.as<Variable>();
        return v && v->name == var;
    }

    // The value var first takes on the given iteration of the loop.
    Expr at_iteration(const string &loop, const Expr &i) const {
        Expr e = value;
        for (auto it = inner_loops.rbegin(); it != inner_loops.rend(); it++) {
            e = Let::make(it->first, it->second.min, e);
        }
        return simplify(Let::make(loop, i, e));
    }

    // The latest iteration of the loop no later than `from` on which var is
    // at or before q, which it never passes.
    Expr iteration_reaching(const string &loop, const Expr &from, const Expr &q) const {
        internal_assert(is_positive_const(stride));
        Expr steps = (at_iteration(loop, from) - q + stride - 1) / stride;
        return simplify(from - steps);
    }
};

// Perform sliding window optimization for all functions
class SlidingWindow : public IRMutator {
    const map<string, Function> &env;
    FuncDependencies deps;

    // A map of which dimensions we've already slid over, and what over, by
    // Func name.
    map<string, map<int, string>> slid_dimensions;

    // Keep track of realizations we want to slide, from innermost to
    // outermost.
    list<Function> sliding;
    // The loops we're inside of, outermost first.
    vector<string> loop_stack;
    // For each let in scope, the loops its value depends on, directly or
    // through other lets.
    Scope<set<string>> let_loops;
    Scope<Interval> bounds_scope;
    Scope<Expr> let_values;
    vector<string> producing;

    using IRMutator::visit;

    // The loops an Expr depends on, directly or through lets.
    set<string> loops_used(const Expr &e) {
        set<string> result;
        visit_with(
            e,
            [&](auto *self, const Let *op) {
                ScopedBinding<set<string>> bind(let_loops, op->name, loops_used(op->value));
                op->body.accept(self);
            },
            [&](auto *self, const Variable *v) {
                if (const set<string> *s = let_loops.find(v->name)) {
                    result.insert(s->begin(), s->end());
                } else if (std::find(loop_stack.begin(), loop_stack.end(), v->name) != loop_stack.end()) {
                    result.insert(v->name);
                }
            });
        return result;
    }

    // The things func can slide over at the serial loop op, currently called
    // name and with the given body. A func not told what to slide over slides
    // over every loop. A func told what to slide over slides over each loop
    // and let it names, at the outermost loop it varies over.
    vector<SlideTarget> slide_targets(const Function &func, const For *op,
                                      const string &name, const Stmt &body) {
        vector<SlideTarget> targets;
        const bool named = !func.schedule().slide_levels().empty();
        if (!named || slides_over(func, op->name)) {
            targets.push_back({name, Variable::make(Int(32), name)});
        }
        if (!named) {
            return targets;
        }

        FindSlideLets finder(func);
        body.accept(&finder);
        for (const SlideLet &l : finder.result) {
            set<string> used = loops_used(l.value);
            size_t outer = 0;
            while (outer < loop_stack.size() && !used.count(loop_stack[outer])) {
                outer++;
            }
            if (outer < loop_stack.size() || !expr_uses_var(l.value, name)) {
                // It slides at an outer or inner loop instead.
                continue;
            }

            SlideTarget t{l.name, l.value, l.loops};
            ConstantInterval stride = derivative_bounds(l.value, name);
            internal_assert(stride.is_single_point());
            t.stride = make_const(Int(32), stride.min);
            targets.push_back(t);
        }
        return targets;
    }

    Stmt visit(const ProducerConsumer *op) override {
        if (!op->is_producer) {
            return IRMutator::visit(op);
        }
        producing.push_back(op->name);
        Stmt s = IRMutator::visit(op);
        producing.pop_back();
        return s;
    }

    Stmt visit(const LetStmt *op) override {
        // Loop extents of splits arrive as constant arithmetic like 2 - 1,
        // which the simplifier only uses as a bound once it's folded.
        bool is_constant = is_pure(op->value);
        visit_with(op->value, [&](auto *, const Variable *) { is_constant = false; });
        Interval b = is_constant ? Interval::single_point(simplify(op->value)) :
                                   bounds_of_expr_in_scope(op->value, bounds_scope);
        ScopedBinding<Interval> bind(bounds_scope, op->name, b);
        ScopedBinding<set<string>> bind_loops(let_loops, op->name, loops_used(op->value));
        ScopedBinding<Expr> bind_value(let_values, op->name,
                                       simplify(expand_expr(op->value, let_values)));
        return IRMutator::visit(op);
    }

    Stmt visit(const Realize *op) override {
        // Find the args for this function
        map<string, Function>::const_iterator iter = env.find(op->name);

        // If it's not in the environment it's some anonymous
        // realization that we should skip (e.g. an inlined reduction)
        if (iter == env.end()) {
            return IRMutator::visit(op);
        }

        // If the Function in question has the same compute_at level
        // as its store_at level, skip it.
        const FuncSchedule &sched = iter->second.schedule();
        if (sched.compute_level() == sched.store_level()) {
            return IRMutator::visit(op);
        }

        // We want to slide innermost first, so put it on the front of
        // the list.
        sliding.push_front(iter->second);
        Stmt new_body = mutate(op->body);
        sliding.pop_front();
        // Remove tracking of slid dimensions when we're done realizing
        // it in case a realization appears elsewhere.
        auto slid_it = slid_dimensions.find(iter->second.name());
        if (slid_it != slid_dimensions.end()) {
            slid_dimensions.erase(slid_it);
        }

        return op->with(op->bounds, op->condition, new_body);
    }

    // Order the funcs realized around a loop so that consumers come before the
    // funcs they consume. This is not the order of the realizations, because
    // e.g. a store_root'd producer is realized outside its consumers.
    vector<Function> consumers_first(const list<Function> &funcs) {
        // depends_on is transitive, so a Func depends on strictly more of the
        // others than anything it consumes does.
        vector<pair<int, Function>> keyed;
        for (const Function &f : funcs) {
            int n = 0;
            for (const Function &g : funcs) {
                n += g.name() != f.name() && deps.depends_on(g.name(), f.name());
            }
            keyed.emplace_back(n, f);
        }
        std::stable_sort(keyed.begin(), keyed.end(),
                         [](const auto &a, const auto &b) { return a.first > b.first; });
        vector<Function> result;
        result.reserve(keyed.size());
        for (const auto &k : keyed) {
            result.push_back(k.second);
        }
        return result;
    }

    Stmt visit(const For *op) override {
        if (!(op->for_type == ForType::Serial || op->for_type == ForType::Unrolled)) {
            loop_stack.push_back(op->name);
            Stmt s = IRMutator::visit(op);
            loop_stack.pop_back();
            return s;
        }
        debug(3) << "Doing sliding window analysis on loop " << op->name << "\n";

        string name = op->name;
        Stmt body = op->body;
        Expr loop_min = op->min;
        Expr loop_max = op->max;

        list<pair<string, Expr>> new_lets;
        // The funcs that slide by rewinding the loop min, and the iteration
        // each of them starts at.
        map<string, Expr> warming_up;
        // The values the lets rewritten by funcs that warm up on the first
        // iteration had before.
        map<string, pair<Expr, Expr>> first_iteration_values;
        // Whether everything that rewound the loop slid over the loop itself,
        // rather than over a let inside it.
        bool rewound_for_loop_only = true;
        // The lets of slid regions that may be empty on some iterations.
        set<string> may_be_empty;
        // The loop min before any warm-up iterations were prepended.
        // <loop>.loop_min follows the loop as we rewind it, so this gets a
        // name of its own.
        string orig_loop_min_name = op->name + ".loop_min.orig";
        Expr orig_loop_min = Variable::make(Int(32), orig_loop_min_name);

        // Slide inner loops first. A func slid over an inner loop requires less
        // of its producers on later iterations, and a producer sliding over
        // this loop has to know that, or it assumes previous iterations
        // computed more than they did.
        {
            Interval lo = bounds_of_expr_in_scope(loop_min, bounds_scope);
            Interval hi = bounds_of_expr_in_scope(loop_max, bounds_scope);
            ScopedBinding<Interval> bind(bounds_scope, name, Interval(lo.min, hi.max));
            loop_stack.push_back(name);
            body = mutate(body);
            loop_stack.pop_back();
        }

        // Nothing slides over a loop with a single iteration, and claiming the
        // dimension here would stop an enclosing loop sliding over it.
        bool one_iteration = is_const_zero(simplify(expand_expr(loop_max - loop_min, let_values)));
        for (const Function &func : consumers_first(one_iteration ? list<Function>{} : sliding)) {
            // Rewinding the loop renames it, so find the targets afresh each
            // time.
            for (size_t k = 0;; k++) {
                vector<SlideTarget> targets = slide_targets(func, op, name, body);
                if (k >= targets.size()) {
                    break;
                }
                const SlideTarget &target = targets[k];
                debug(3) << "Doing sliding window analysis on function " << func.name()
                         << " over " << target.var << "\n";

                // This func needs to be warmed up in time for its
                // earliest-starting consumer, which may mean rewinding the
                // loop even further than they did.
                Expr consumed_from = deps.consumed_from(func.name(), warming_up, orig_loop_min);

                map<int, string> &slid_dims = slid_dimensions[func.name()];
                size_t old_slid_dims_size = slid_dims.size();

                Interval min_bounds = bounds_of_expr_in_scope(loop_min, bounds_scope);
                Interval max_bounds = bounds_of_expr_in_scope(loop_max, bounds_scope);
                ScopedBinding<Interval> bind_bounds(bounds_scope, name,
                                                    Interval(min_bounds.min, max_bounds.max));

                SlidingWindowOnFunctionAndLoop slider(func, target.var,
                                                      target.at_iteration(name, consumed_from),
                                                      target.at_iteration(name, loop_max),
                                                      target.stride,
                                                      op->for_type == ForType::Unrolled,
                                                      slid_dims, bounds_scope,
                                                      first_iteration_values,
                                                      target.is_loop() ? "" : name, producing);

                body = slider(body);
                const SlideDecision &decision = slider.decision;
                user_assert(func.schedule().slide_levels().empty() || !decision.considered ||
                            !decision.rejected)
                    << "Func " << func.name() << " was told to slide over "
                    << slide_level_name(func, target.is_loop() ? name : target.var)
                    << ", but it can't slide there because " << decision.rejected << ".\n";

                if (decision.slid() && decision.may_be_empty) {
                    string prefix = func.name() + ".s" + std::to_string(func.updates().size()) +
                                    "." + decision.dim;
                    may_be_empty.insert(prefix + ".min");
                    may_be_empty.insert(prefix + ".max");
                }

                if (decision.warmup_start.defined()) {
                    // An earlier func may already have rewound the loop
                    // further than this, so keep the earlier of the two.
                    Expr warmup_start = target.iteration_reaching(name, orig_loop_min,
                                                                  decision.warmup_start);
                    rewound_for_loop_only &= target.is_loop();
                    warming_up[func.name()] = warmup_start;
                    Expr new_loop_min = can_prove(warmup_start <= loop_min) ?
                                            warmup_start :
                                            simplify(min(warmup_start, loop_min));

                    // Rename the loop var in the body, and with it any
                    // reference to the loop's min, so that <loop>.loop_min
                    // keeps meaning the min of that loop. Storage folding
                    // relies on it.
                    string new_name = name + ".$n";
                    loop_min = Variable::make(Int(32), new_name + ".loop_min");
                    body = substitute({{name, Variable::make(Int(32), new_name)},
                                       {name + ".loop_min", loop_min}},
                                      body);
                    body = SubstitutePrefetchVar(name, new_name)(body);

                    name = new_name;

                    // The new loop interval is the new loop min to the old loop max.
                    new_lets.emplace_front(name + ".loop_min", new_loop_min);
                }

                if (slid_dims.size() > old_slid_dims_size) {
                    // Let storage folding know there's now a read-after-write
                    // hazard here, where the variable slid over is defined. A
                    // loop may have been renamed above.
                    string var = target.is_loop() ? name : target.var;
                    Stmt marker = Evaluate::make(
                        Call::make(Int(32), Call::sliding_window_marker,
                                   {func.name(), Variable::make(Int(32), var)},
                                   Call::Intrinsic));
                    if (target.is_loop()) {
                        body = Block::make(marker, body);
                    } else {
                        body = mutate_with(body, [&](auto *self, const LetStmt *l) -> Stmt {
                            if (l->name == var) {
                                return LetStmt::make(l->name, l->value, Block::make(marker, l->body));
                            }
                            return self->visit_base(l);
                        });
                    }
                }
            }
        }

        if (!may_be_empty.empty()) {
            ClampToEnclosingRegions clamp(may_be_empty, let_values);
            body = clamp(body);
            for (const string &n : clamp.aliases) {
                body = LetStmt::make(n + ".enclosing", Variable::make(Int(32), n), body);
            }
        }

        if (!warming_up.empty()) {
            // The loop now starts before the original loop min. Everything the
            // extra iterations aren't there to warm up must be skipped over.
            body = InjectWarmupGuards(warming_up, name, orig_loop_min, deps,
                                      rewound_for_loop_only)(body);
        }

        if (body.same_as(op->body) && loop_min.same_as(op->min) && loop_max.same_as(op->max) && name == op->name) {
            return op;
        } else {
            Stmt result = For::make(name, loop_min, loop_max, op->for_type, op->partition_policy, op->device_api, body);
            for (const auto &i : new_lets) {
                result = LetStmt::make(i.first, i.second, result);
            }
            return LetStmt::make(orig_loop_min_name, op->min, result);
        }
    }

    Stmt visit(const IfThenElse *op) override {
        // Each branch starts from the dimensions slid before the if, and a
        // dimension slid in either branch has been slid after it.
        map<string, map<int, string>> old_slid_dimensions = slid_dimensions;
        Stmt then_case = mutate(op->then_case);
        map<string, map<int, string>> slid_in_then = std::move(slid_dimensions);
        slid_dimensions = std::move(old_slid_dimensions);
        Stmt else_case = mutate(op->else_case);
        for (const auto &[f, dims] : slid_in_then) {
            slid_dimensions[f].insert(dims.begin(), dims.end());
        }
        if (then_case.same_as(op->then_case) && else_case.same_as(op->else_case)) {
            return op;
        } else {
            return IfThenElse::make(op->condition, then_case, else_case);
        }
    }

public:
    SlidingWindow(const map<string, Function> &e)
        : env(e), deps(e) {
    }
};

}  // namespace

Stmt sliding_window(const Stmt &s, const map<string, Function> &env) {
    return SlidingWindow(env)(s);
}

}  // namespace Internal
}  // namespace Halide
