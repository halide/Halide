#include <algorithm>
#include <set>
#include <utility>

#include "ApplySplit.h"
#include "CSE.h"
#include "CodeGen_GPU_Dev.h"
#include "ExprUsesVar.h"
#include "Func.h"
#include "IREquality.h"
#include "IRMutator.h"
#include "IROperator.h"
#include "IRPrinter.h"
#include "Inline.h"
#include "Prefetch.h"
#include "Qualify.h"
#include "ScheduleFunctions.h"
#include "Simplify.h"
#include "Solve.h"
#include "Substitute.h"
#include "Target.h"
#include "Util.h"
#include "Var.h"

namespace Halide {
namespace Internal {

using std::map;
using std::pair;
using std::set;
using std::string;
using std::vector;

namespace {

std::ostream &operator<<(std::ostream &out, const std::vector<Function> &v) {
    out << "{ ";
    for (size_t i = 0; i < v.size(); ++i) {
        out << v[i].name();
        if (i != v.size() - 1) {
            out << ", ";
        }
    }
    out << " }";
    return out;
}

// A structure representing a containing LetStmt, IfThenElse, or For
// loop. Used in build_provide_loop_nest below. Both If and IfInner represent
// IfThenElse stmts, however, IfInner should not be reordered to outside of
// a for loop.
struct Container {
    enum Type { For,
                Let,
                If,
                IfInner };
    Type type;
    // If it's a for loop, the index in the dims list.
    int dim_idx;
    string name;
    Expr value;

    Container(Type type, int dim_idx, string name, Expr value)
        : type(type), dim_idx(dim_idx), name(std::move(name)), value(std::move(value)) {
    }
};

bool var_name_match(const string &v1, const string &v2) {
    return ((v1 == v2) ||
            Internal::ends_with(v1, "." + v2) ||
            Internal::ends_with(v2, "." + v1));
}

class ContainsImpureCall : public IRVisitor {
    using IRVisitor::visit;

    void visit(const Call *op) override {
        if (!op->is_pure()) {
            result = true;
        } else {
            IRVisitor::visit(op);
        }
    }

public:
    bool result = false;
};

bool contains_impure_call(const Expr &expr) {
    ContainsImpureCall is_not_pure;
    expr.accept(&is_not_pure);
    return is_not_pure.result;
}

// A mutator that performs a substitute operation only on either the values or the
// arguments of Provide nodes.
class SubstituteIn : public IRGraphMutator {
    const string &name;
    const Expr &value;
    bool calls;
    bool provides;

    using IRMutator::visit;

    Stmt visit(const Provide *p) override {
        if (!provides) {
            return IRMutator::visit(p);
        }
        vector<Expr> args;
        bool changed = false;
        for (const Expr &i : p->args) {
            args.push_back(graph_substitute(name, value, i));
            changed = changed || !args.back().same_as(i);
        }
        if (changed) {
            return p->with(p->values, args, p->predicate);
        } else {
            return p;
        }
    }

    Expr visit(const Call *op) override {
        Expr result = IRMutator::visit(op);
        if (calls && op->call_type == Call::Halide) {
            result = graph_substitute(name, value, op);
        }
        return result;
    }

public:
    SubstituteIn(const string &name, const Expr &value, bool calls, bool provides)
        : name(name), value(value), calls(calls), provides(provides) {
    }
};

Stmt substitute_in(const string &name, const Expr &value, bool calls, bool provides, const Stmt &s) {
    return SubstituteIn(name, value, calls, provides)(s);
}

class AddPredicates : public IRGraphMutator {
    const Expr &cond;
    const Function &func;
    ApplySplitResult::Type type;

    using IRMutator::visit;

    Stmt visit(const Provide *p) override {
        auto [args, changed_args] = mutate_with_changes(p->args);
        auto [values, changed_values] = mutate_with_changes(p->values);
        Expr predicate = mutate(p->predicate);
        if (type == ApplySplitResult::BlendProvides) {
            int idx = 0;
            for (Expr &v : values) {
                // A Func referring to its own prior value; must not resolve
                // through a global wrapper.
                v = select(cond, v, Call::make(func, args, idx++,
                                               /*follow_global_wrappers=*/false));
            }
            return p->with(values, args, predicate);
        } else if (type == ApplySplitResult::PredicateProvides) {
            return p->with(values, args, predicate && cond);
        } else if (changed_args || changed_values || !predicate.same_as(p->predicate)) {
            return p->with(values, args, predicate);
        } else {
            return p;
        }
    }

    Expr visit(const Call *op) override {
        Expr result = IRMutator::visit(op);
        if (type == ApplySplitResult::PredicateCalls && op->call_type == Call::Halide) {
            result = Call::make(op->type, Call::if_then_else, {cond, result}, Call::PureIntrinsic);
        }
        return result;
    }

public:
    AddPredicates(const Expr &cond, const Function &func, ApplySplitResult::Type type)
        : cond(cond), func(func), type(type) {
    }
};

Stmt add_predicates(const Expr &cond, const Function &func, ApplySplitResult::Type type, const Stmt &s) {
    return AddPredicates(cond, func, type)(s);
}

// The dimensions of a stage whose extent is known, from a bound,
// align_bounds, or an RDom, to be a multiple of some Expr.
map<string, Expr> known_extent_alignments(const FuncSchedule &func_s, const StageSchedule &stage_s) {
    map<string, Expr> result;
    for (const auto &entry : func_s.bounds()) {
        const Bound &i = entry.second;
        if (i.extent.defined()) {
            result[i.var] = i.extent;
        }
        if (i.modulus.defined()) {
            result[i.var] = i.modulus;
        }
    }
    for (const ReductionVariable &i : stage_s.rvars()) {
        result[i.var] = i.extent;
    }
    return result;
}

// Build a loop nest about a provide node using a schedule
Stmt build_loop_nest(
    const Stmt &body,
    const string &prefix,
    int start_fuse,
    const Function &func,
    const Definition &def) {
    const auto &dims = func.args();
    const auto &func_s = func.schedule();
    const auto &stage_s = def.schedule();

    // We'll build it from inside out, starting from the body,
    // then wrapping it in for loops.
    Stmt stmt = body;

    // Splits add the dims that come from their inside.
    map<string, Expr> dim_extent_alignment = known_extent_alignments(func_s, stage_s);

    vector<Split> splits = stage_s.splits();

    // Find all the predicated inner variables. We can't split these.
    set<string> predicated_vars;
    for (const Split &split : splits) {
        if (split.tail == TailStrategy::PredicateLoads || split.tail == TailStrategy::PredicateStores) {
            predicated_vars.insert(split.inner);
        }
    }

    // Define the function args in terms of the loop variables using the splits
    for (const Split &split : splits) {
        user_assert(predicated_vars.count(split.old_var) == 0)
            << "Cannot split a loop variable resulting from a split using PredicateLoads or PredicateStores.";

        vector<ApplySplitResult> splits_result = apply_split(split, prefix, dim_extent_alignment);

        // To ensure we substitute all indices used in call or provide,
        // we need to substitute all lets in, so we correctly guard x in
        // an example like let a = 2*x in a + f[a].
        stmt = substitute_in_all_lets(stmt);
        for (const auto &res : splits_result) {
            switch (res.type) {
            case ApplySplitResult::Substitution:
                stmt = graph_substitute(res.name, res.value, stmt);
                break;
            case ApplySplitResult::SubstitutionInCalls:
                stmt = substitute_in(res.name, res.value, true, false, stmt);
                break;
            case ApplySplitResult::SubstitutionInProvides:
                stmt = substitute_in(res.name, res.value, false, true, stmt);
                break;
            case ApplySplitResult::BlendProvides:
            case ApplySplitResult::PredicateCalls:
            case ApplySplitResult::PredicateProvides:
                stmt = add_predicates(res.value, func, res.type, stmt);
                break;
            case ApplySplitResult::LetStmt:
                stmt = LetStmt::make(res.name, res.value, stmt);
                break;
            case ApplySplitResult::Predicate:
                stmt = IfThenElse::make(res.value, stmt, Stmt());
                break;
            }
        }
        stmt = common_subexpression_elimination(stmt);
    }

    // Order the Ifs, Fors, and Lets for bounds inference
    // to generate tighter bounds and put the bound variables
    // in the right place.
    // This is not a generic loop invariant code motion step.
    // In particular there are dangling references to bound
    // variables that are not defined yet, so we can't rely
    // on the loop invariant code motion pass.

    // All containing lets and fors. Outermost first.
    vector<Container> nest;
    nest.reserve(stage_s.dims().size());

    // Put the desired loop nest into the containers vector.
    for (int i = (int)stage_s.dims().size() - 1; i >= 0; i--) {
        const Dim &dim = stage_s.dims()[i];
        nest.emplace_back(Container::For, i, prefix + dim.var, Expr());
    }

    vector<Container> pred_container;
    // Strip off the lets/ifs into the containers vector.
    while (!stmt.same_as(body)) {
        const auto *let = stmt.as<LetStmt>();
        const auto *if_else = stmt.as<IfThenElse>();
        if (let) {
            nest.emplace_back(Container::Let, 0, let->name, let->value);
            stmt = let->body;
        } else if (if_else && !if_else->else_case.defined()) {
            pred_container.emplace_back(Container::If, 0, "", if_else->condition);
            stmt = if_else->then_case;
        } else {
            break;
        }
    }

    // Add appropriate predicates on the fused loop vars to ensure we don't
    // go out of bounds. Ignore the __outermost dims since it's going to be
    // removed later anyway. These have to be added as outermost as possible as
    // some let stmts (e.g. the rebase let stmt) might depend on these vars;
    // otherwise, this may mess up the bounds_touched computation.
    int n_predicates_inner = 0;
    for (int i = start_fuse; (i >= 0) && (i < (int)stage_s.dims().size() - 1); ++i) {
        string dim_var = prefix + stage_s.dims()[i].var;
        Expr var = Variable::make(Int(32), dim_var);
        Expr max = Variable::make(Int(32), dim_var + ".loop_max");
        Expr min = Variable::make(Int(32), dim_var + ".loop_min");
        // Use 'var', the variable which bounds we're constraining as the
        // container name, so that we can use it later to check if a LetStmt
        // value depends on 'var'.
        nest.emplace_back(Container::IfInner, 0, dim_var, likely(var >= min));
        nest.emplace_back(Container::IfInner, 0, dim_var, likely(var <= max));
        n_predicates_inner += 2;
    }

    // Put all the reduction domain predicates into the containers vector.
    for (Expr pred : def.split_predicate()) {
        pred = qualify(prefix, pred);
        // Add a likely qualifier if there isn't already one
        if (Call::as_intrinsic(pred, {Call::likely, Call::likely_if_innermost})) {
            pred = likely(pred);
        }
        pred_container.emplace_back(Container::If, 0, "", pred);
    }
    int n_predicates = (int)(pred_container.size());

    nest.insert(nest.end(), pred_container.begin(), pred_container.end());

    // Resort the containers vector so that lets are as far outwards
    // as possible. Use reverse insertion sort. Start at the first letstmt.
    for (int i = (int)stage_s.dims().size(); i < (int)nest.size() - n_predicates_inner - n_predicates; i++) {
        // Only push up LetStmts.
        internal_assert(nest[i].value.defined());
        internal_assert(nest[i].type == Container::Let);
        if (!is_pure(nest[i].value)) {
            continue;
        }

        for (int j = i - 1; j >= 0; j--) {
            // Try to push it up by one.
            internal_assert(nest[j + 1].value.defined());
            if (!expr_uses_var(nest[j + 1].value, nest[j].name)) {
                std::swap(nest[j + 1], nest[j]);
            } else {
                break;
            }
        }
    }

    // Sort the predicate guards for the fused loops so they are as far outwards
    // as possible. IfInner should not be reordered to outside a for loop.
    for (int i = (int)nest.size() - n_predicates_inner - n_predicates;
         i < (int)nest.size() - n_predicates;
         i++) {
        // Only push up IfThenElse.
        internal_assert(nest[i].value.defined());
        internal_assert(nest[i].type == Container::IfInner);

        // Cannot lift out the predicate guard if it contains call to non-pure function
        if (contains_impure_call(nest[i].value)) {
            continue;
        }

        for (int j = i - 1; j >= 0; j--) {
            // Try to push it up by one.
            internal_assert(nest[j + 1].value.defined());

            if (!expr_uses_var(nest[j + 1].value, nest[j].name) &&
                (nest[j].type != Container::For)) {
                std::swap(nest[j + 1], nest[j]);
            } else {
                break;
            }
        }
    }

    // Sort the ifs so they are as far outwards as possible.
    // BoxesTouched trims the domain of a variable within a scope of if-then-else
    // based on the likely condition. However, it doesn't do it transitively; it
    // doesn't trim the domains of other variables that directly/indirectly
    // depend on the original variable in the likely condition outside the scope
    // of the if-then-else. That's why it's necessary to move the ifs as far
    // outwards as possible, so that those variables can have tighter bounds.
    for (int i = (int)nest.size() - n_predicates; i < (int)nest.size(); i++) {
        // Only push up IfThenElse.
        internal_assert(nest[i].value.defined());
        internal_assert(nest[i].type == Container::If);

        // Cannot lift out the 'if' if it contains call to non-pure function
        if (contains_impure_call(nest[i].value)) {
            continue;
        }

        for (int j = i - 1; j >= 0; j--) {
            // Try to push it up by one.
            internal_assert(nest[j + 1].value.defined());

            if (!expr_uses_var(nest[j + 1].value, nest[j].name)) {
                std::swap(nest[j + 1], nest[j]);
            } else {
                break;
            }
        }
    }

    // Rewrap the statement in the containing lets and fors.
    for (const auto &container : reverse_view(nest)) {
        if (container.type == Container::Let) {
            internal_assert(container.value.defined());
            stmt = LetStmt::make(container.name, container.value, stmt);
        } else if ((container.type == Container::If) || (container.type == Container::IfInner)) {
            internal_assert(container.value.defined());
            stmt = IfThenElse::make(container.value, stmt, Stmt());
        } else {
            internal_assert(container.type == Container::For);
            const Dim &dim = stage_s.dims()[container.dim_idx];
            Expr min = Variable::make(Int(32), container.name + ".loop_min");
            Expr max = Variable::make(Int(32), container.name + ".loop_max");
            stmt = For::make(container.name, min, max, dim.for_type, dim.partition_policy, dim.device_api, stmt);
        }
    }

    // Define the bounds on the split dimensions using the bounds
    // on the function args.
    for (const Split &split : reverse_view(splits)) {
        vector<std::pair<string, Expr>> let_stmts = compute_loop_bounds_after_split(split, prefix);
        for (const auto &let_stmt : let_stmts) {
            stmt = LetStmt::make(let_stmt.first, let_stmt.second, stmt);
        }
    }

    // Define the bounds on the outermost dummy dimension.
    {
        string o = prefix + Var::outermost().name();
        stmt = LetStmt::make(o + ".loop_min", 0, stmt);
        stmt = LetStmt::make(o + ".loop_max", 0, stmt);
    }

    // Define the loop mins and extents in terms of the mins and maxs produced
    // by bounds inference. These are simple new_var = old_var lets, but we
    // can't just substitute because there are shadowed copies of .min/.max and
    // the loop_min and loop_max must be in terms of the .min/.max at *this*
    // loop level.

    for (const std::string &i : dims) {
        string var = prefix + i;
        Expr max = Variable::make(Int(32), var + ".max");
        Expr min = Variable::make(Int(32), var + ".min");  // Inject instance name here? (compute instance names during lowering)
        stmt = LetStmt::make(var + ".loop_min", min, stmt);
        stmt = LetStmt::make(var + ".loop_max", max, stmt);
    }

    // Define the loop mins and extents for the reduction domain (if there is any)
    // in terms of the mins and maxs produced by bounds inference
    for (const ReductionVariable &rv : stage_s.rvars()) {
        string p = prefix + rv.var;
        Expr rmin = Variable::make(Int(32), p + ".min");
        Expr rmax = Variable::make(Int(32), p + ".max");
        stmt = LetStmt::make(p + ".loop_min", rmin, stmt);
        stmt = LetStmt::make(p + ".loop_max", rmax, stmt);
    }

    return stmt;
}

// A Stage's Definition may be expanded, by build_provide_loop_nest below,
// into several Provide nodes: one per (possibly recursively nested)
// specialization, plus the base/default Definition. stream_stores() is set
// independently on each of these, so return true if *any* of them (reachable
// via a non-failing specialization) requests it. Used to decide whether a
// fence is needed after this Stage's production; it's safe to over-fence a
// branch that didn't ask for streaming, but not to under-fence one that did.
bool any_specialization_requests_streaming(const Definition &def) {
    if (def.schedule().stream_stores()) {
        return true;
    }
    for (const Specialization &s : def.specializations()) {
        if (s.failure_message.empty() && any_specialization_requests_streaming(s.definition)) {
            return true;
        }
    }
    return false;
}

// Brackets a specialize() branch's body with a pair of uniquely-named
// Call::specialization_branch_marker Evaluates, inside any leading LetStmt
// chain rather than outside it.
//
// Sibling branches are often identical until the specialize() guard's
// implications simplify them apart, so without markers Simplify's
// branch-merging rules treat "identical" as "redundant" and merge them.
// Both ends need marking, since a shared prefix or suffix can still get
// hoisted out even when the marked ends differ.
//
// Markers go inside the leading LetStmt chain, not outside it, because
// build_produce_definition()'s compute_with/fused-loop path peels that
// chain off the result to hoist per-dimension loop bound bindings into a
// scope shared with any fused Func. A Block wrapping the whole result
// would hide those lets from that peel, so we peel them off here
// ourselves and rewrap them around the marked body.
//
// remove_specialization_branch_markers() (StorageFlattening.cpp) strips
// these back out once branches have actually diverged for real.
Stmt mark_specialization_branch(Stmt body) {
    vector<pair<string, Expr>> lets;
    while (const LetStmt *let = body.as<LetStmt>()) {
        lets.emplace_back(let->name, let->value);
        body = let->body;
    }

    Expr front_marker = Call::make(Int(32), Call::specialization_branch_marker,
                                   {StringImm::make(unique_name('s'))}, Call::Intrinsic);
    Expr back_marker = Call::make(Int(32), Call::specialization_branch_marker,
                                  {StringImm::make(unique_name('s'))}, Call::Intrinsic);
    body = Block::make({Evaluate::make(front_marker), std::move(body), Evaluate::make(back_marker)});

    for (const auto &[name, value] : reverse_view(lets)) {
        body = LetStmt::make(name, value, body);
    }
    return body;
}

// Build a loop nest about a provide node using a schedule
Stmt build_provide_loop_nest(const map<string, Function> &env,
                             const string &prefix,
                             const Function &func,
                             const Definition &def,
                             int start_fuse,
                             bool is_update) {

    internal_assert(!is_update == def.is_init());

    // Default stored values
    vector<Expr> site(def.args().size());
    vector<Expr> values(def.values().size());
    for (size_t i = 0; i < values.size(); i++) {
        Expr v = def.values()[i];
        v = qualify(prefix, v);
        values[i] = v;
        debug(3) << "Value " << i << " = " << v << "\n";
    }

    // Default stored locations
    for (size_t i = 0; i < def.args().size(); i++) {
        Expr s = def.args()[i];
        s = qualify(prefix, s);
        site[i] = s;
        debug(3) << "Site " << i << " = " << s << "\n";
    }

    // Make the (multi-dimensional multi-valued) store node.
    Stmt body = Provide::make(func.name(), values, site, const_true());
    if (def.schedule().atomic()) {  // Add atomic node.
        bool any_unordered_parallel = false;
        for (const auto &d : def.schedule().dims()) {
            any_unordered_parallel |= is_unordered_parallel(d.for_type);
        }
        if (any_unordered_parallel) {
            // If required, we will allocate a mutex buffer called func.name() + ".mutex"
            // The buffer is added in the AddAtomicMutex pass.
            body = Atomic::make(func.name(), func.name() + ".mutex", body);
        } else {
            // No mutex is required if there is no parallelism, and it
            // wouldn't work if all parallelism is synchronous
            // (e.g. vectorization). Vectorization and the like will
            // need to handle atomic nodes specially, by either
            // emitting VectorReduce ops or scalarizing.
            body = Atomic::make(func.name(), std::string{}, body);
        }
    }
    if (def.schedule().stream_stores()) {
        // Wrapped outside any Atomic node (rather than inside it), so that
        // passes between here and storage flattening which pattern-match an
        // Atomic node's body as being directly a Provide node (e.g.
        // SplitTuples) continue to see that exact shape.
        body = StreamingStore::make(func.name(), body);
    }
    if (const auto &names = def.schedule().stream_loads_names(); !names || !names->empty()) {
        body = StreamingLoads::make(names, body);
    }

    // Default schedule/values if there is no specialization
    Stmt stmt = build_loop_nest(body, prefix, start_fuse, func, def);
    stmt = inject_placeholder_prefetch(stmt, env, prefix, def.schedule().prefetches());

    // Make any specialized copies. Mark every sibling branch at this level
    // (this base case, and each then_case below) so equal() can't merge two
    // of them once they've simplified to look alike. Funcs with no
    // specializations are left untouched: no siblings to disambiguate, so
    // marking would just be needless overhead.
    const vector<Specialization> &specializations = def.specializations();
    if (!specializations.empty()) {
        stmt = mark_specialization_branch(stmt);
    }
    for (size_t i = specializations.size(); i > 0; i--) {
        const Specialization &s = specializations[i - 1];
        if (s.failure_message.empty()) {
            Stmt then_case = build_provide_loop_nest(env, prefix, func, s.definition, start_fuse, is_update);
            // Only marks s.definition's own nested specializations, if any --
            // doesn't know it's also our sibling here, so we mark it too.
            then_case = mark_specialization_branch(then_case);
            stmt = IfThenElse::make(s.condition, then_case, stmt);
        } else {
            internal_assert(is_const_one(s.condition));
            // specialize_fail() should only be possible on the final specialization
            internal_assert(i == specializations.size());
            Expr specialize_fail_error =
                Internal::Call::make(Int(32),
                                     "halide_error_specialize_fail",
                                     {StringImm::make(s.failure_message)},
                                     Internal::Call::Extern);
            // Since this is the final specialization, we can make
            // this the else clause
            stmt = AssertStmt::make(const_false(), specialize_fail_error);
        }
    }

    return stmt;
}

// Turn a function into a loop nest that computes it. It will
// refer to external vars of the form function_name.arg_name.min
// and function_name.arg_name.extent to define the bounds over
// which it should be realized. It will compute at least those
// bounds (depending on splits, it may compute more). This loop
// won't do any allocation.
Stmt build_extern_produce(const map<string, Function> &env, Function f, const Target &target) {
    // Call the external function

    // Build an argument list
    vector<Expr> extern_call_args;
    const vector<ExternFuncArgument> &args = f.extern_arguments();

    const string &extern_name = f.extern_function_name();

    // We need to generate crops of the input and output buffers if the
    // extern stage has some non-extern loops, aside from the outermost
    // placeholder.
    bool needs_crops = false;
    if (!f.definition().schedule().dims().empty()) {
        size_t extern_count = 0;
        for (const Dim &d : f.definition().schedule().dims()) {
            extern_count += d.for_type == ForType::Extern ? 1 : 0;
        }
        needs_crops = extern_count + 1 < f.definition().schedule().dims().size();
    }

    vector<pair<string, Expr>> lets;

    // Iterate through all of the input args to the extern
    // function building a suitable argument list for the
    // extern function call.
    vector<pair<Expr, int>> buffers_to_annotate;
    vector<Expr> buffers_contents_to_annotate;
    vector<pair<Expr, string>> buffers_to_check;
    vector<pair<Expr, Expr>> cropped_buffers;
    for (const ExternFuncArgument &arg : args) {
        if (arg.is_expr()) {
            extern_call_args.push_back(arg.expr);
        } else if (arg.is_func()) {
            Function input(arg.func);
            if (!needs_crops && input.schedule().store_level() == input.schedule().compute_level()) {
                for (int k = 0; k < input.outputs(); k++) {
                    string buf_name = input.name();
                    if (input.outputs() > 1) {
                        buf_name += "." + std::to_string(k);
                    }
                    buf_name += ".buffer";
                    Expr buffer = Variable::make(type_of<struct halide_buffer_t *>(), buf_name);
                    extern_call_args.push_back(buffer);
                    buffers_to_annotate.emplace_back(buffer, input.dimensions());
                    buffers_contents_to_annotate.push_back(buffer);
                }
            } else {
                // Make a local crop of just the region required,
                // in case the input was folded. We have no
                // protocol for passing folded buffers to extern
                // stages, so if the fold does indeed occur, we'll
                // assert later that the crop doesn't cross over a
                // fold.
                string stage_name = input.name() + ".s" + std::to_string(input.updates().size()) + ".";
                const vector<string> &input_args = input.args();
                for (int k = 0; k < input.outputs(); k++) {
                    string src_buf_name = input.name();
                    if (input.outputs() > 1) {
                        src_buf_name += "." + std::to_string(k);
                    }
                    src_buf_name += ".buffer";
                    Expr src_buffer = Variable::make(type_of<struct halide_buffer_t *>(), src_buf_name);

                    Expr alloca_size = Call::make(Int(32), Call::size_of_halide_buffer_t, {}, Call::Intrinsic);
                    Expr cropped_input = Call::make(type_of<struct halide_buffer_t *>(), Call::alloca,
                                                    {alloca_size}, Call::Intrinsic);

                    vector<Expr> args(5);
                    args[0] = cropped_input;
                    args[1] = Call::make(type_of<struct halide_dimension_t *>(), Call::alloca,
                                         {(int)sizeof(halide_dimension_t) * input.dimensions()}, Call::Intrinsic);
                    args[2] = src_buffer;

                    vector<Expr> mins, extents;
                    internal_assert(input.dimensions() == (int)input_args.size());
                    for (const string &arg : input_args) {
                        string var = stage_name + arg;
                        Expr min = Variable::make(Int(32), var + ".min");
                        Expr max = Variable::make(Int(32), var + ".max");
                        mins.push_back(min);
                        extents.push_back(max - min + 1);
                    }
                    args[3] = Call::make(type_of<const int *>(), Call::make_struct, mins, Call::Intrinsic);
                    args[4] = Call::make(type_of<const int *>(), Call::make_struct, extents, Call::Intrinsic);

                    cropped_input = Call::make(type_of<struct halide_buffer_t *>(), Call::buffer_crop,
                                               args, Call::Extern);

                    string buf_name = input.name() + "." + std::to_string(k) + ".tmp_buffer";
                    extern_call_args.push_back(Variable::make(type_of<struct halide_buffer_t *>(), buf_name));
                    buffers_to_annotate.emplace_back(extern_call_args.back(), input.dimensions());
                    buffers_contents_to_annotate.push_back(cropped_input);
                    cropped_buffers.emplace_back(extern_call_args.back(), src_buffer);
                    lets.emplace_back(buf_name, cropped_input);
                }
            }
        } else if (arg.is_buffer()) {
            Buffer<> b = arg.buffer;
            Parameter p(b.type(), true, b.dimensions(), b.name());
            p.set_buffer(b);
            Expr buf = Variable::make(type_of<struct halide_buffer_t *>(), b.name() + ".buffer", p);
            extern_call_args.push_back(buf);
            buffers_to_annotate.emplace_back(buf, b.dimensions());
            buffers_contents_to_annotate.push_back(buf);
        } else if (arg.is_image_param()) {
            Parameter p = arg.image_param;
            Expr buf = Variable::make(type_of<struct halide_buffer_t *>(), p.name() + ".buffer", p);
            extern_call_args.push_back(buf);
            // Do not annotate ImageParams: both the halide_buffer_t itself,
            // and the contents it points to, should be filled by the caller;
            // if we mark it here, we might mask a missed initialization.
            // buffers_to_annotate.push_back(buf);
            // buffers_contents_to_annotate.push_back(buf);
        } else {
            internal_error << "Bad ExternFuncArgument type\n";
        }
    }

    // Grab the halide_buffer_t's representing the output. If the
    // store level matches the compute level, then we can use the
    // ones already injected by allocation bounds inference. If
    // it's the output to the pipeline then it will similarly be
    // in the symbol table.
    if (!needs_crops && f.schedule().store_level() == f.schedule().compute_level()) {
        for (int j = 0; j < f.outputs(); j++) {
            string buf_name = f.name();
            if (f.outputs() > 1) {
                buf_name += "." + std::to_string(j);
            }
            buf_name += ".buffer";
            Expr buffer = Variable::make(type_of<struct halide_buffer_t *>(), buf_name);
            extern_call_args.push_back(buffer);
            // Since this is a temporary, internal-only buffer, make sure it's marked.
            // (but not the contents! callee is expected to fill that in.)
            buffers_to_annotate.emplace_back(buffer, f.dimensions());
            buffers_to_check.emplace_back(buffer, buf_name);
        }
    } else {
        // Store level doesn't match compute level. Make an output
        // buffer just for this subregion.
        string stage_name = f.name() + ".s0.";
        const vector<string> &f_args = f.args();
        for (int j = 0; j < f.outputs(); j++) {
            string src_buf_name = f.name();
            if (f.outputs() > 1) {
                src_buf_name += "." + std::to_string(j);
            }
            src_buf_name += ".buffer";
            Expr src_buffer = Variable::make(type_of<struct halide_buffer_t *>(), src_buf_name);

            Expr alloca_size = Call::make(Int(32), Call::size_of_halide_buffer_t, {}, Call::Intrinsic);
            Expr output_buffer_t = Call::make(type_of<struct halide_buffer_t *>(), Call::alloca,
                                              {alloca_size}, Call::Intrinsic);

            vector<Expr> args(5);
            args[0] = output_buffer_t;
            args[1] = Call::make(type_of<struct halide_dimension_t *>(), Call::alloca,
                                 {(int)sizeof(halide_dimension_t) * f.dimensions()}, Call::Intrinsic);
            args[2] = src_buffer;

            vector<Expr> mins, extents;
            internal_assert(f.dimensions() == (int)f_args.size());
            for (const string &arg : f_args) {
                string var = stage_name + arg;
                Expr min = Variable::make(Int(32), var + ".min");
                Expr max = Variable::make(Int(32), var + ".max");
                mins.push_back(min);
                extents.push_back(max - min + 1);
            }
            args[3] = Call::make(type_of<const int *>(), Call::make_struct, mins, Call::Intrinsic);
            args[4] = Call::make(type_of<const int *>(), Call::make_struct, extents, Call::Intrinsic);

            output_buffer_t = Call::make(type_of<struct halide_buffer_t *>(), Call::buffer_crop, args,
                                         Call::Extern);

            string buf_name = f.name() + "." + std::to_string(j) + ".tmp_buffer";
            extern_call_args.push_back(Variable::make(type_of<struct halide_buffer_t *>(), buf_name));
            // Since this is a temporary, internal-only buffer, make sure it's marked.
            // (but not the contents! callee is expected to fill that in.)
            buffers_to_annotate.emplace_back(extern_call_args.back(), f.dimensions());
            cropped_buffers.emplace_back(extern_call_args.back(), src_buffer);
            lets.emplace_back(buf_name, output_buffer_t);
            buffers_to_check.emplace_back(extern_call_args.back(), buf_name);
        }
    }

    Stmt pre_call, post_call;
    if (target.has_feature(Target::MSAN)) {
        // Mark the buffers as initialized before calling out.
        for (const auto &p : buffers_to_annotate) {
            Expr buffer = p.first;
            int dimensions = p.second;
            // Return type is really 'void', but no way to represent that in our IR.
            // Precedent (from halide_print, etc) is to use Int(32) and ignore the result.
            Expr sizeof_buffer_t = cast<uint64_t>(
                Call::make(Int(32), Call::size_of_halide_buffer_t, {}, Call::Intrinsic));
            Stmt mark_buffer =
                Evaluate::make(Call::make(Int(32), "halide_msan_annotate_memory_is_initialized",
                                          {buffer, sizeof_buffer_t}, Call::Extern));
            Expr shape = Call::make(type_of<halide_dimension_t *>(), Call::buffer_get_shape, {buffer},
                                    Call::Extern);
            Expr shape_size = Expr((uint64_t)(sizeof(halide_dimension_t) * dimensions));
            Stmt mark_shape =
                Evaluate::make(Call::make(Int(32), "halide_msan_annotate_memory_is_initialized",
                                          {shape, shape_size}, Call::Extern));

            mark_buffer = Block::make(mark_buffer, mark_shape);

            if (!is_no_op(pre_call)) {
                pre_call = Block::make(pre_call, mark_buffer);
            } else {
                pre_call = mark_buffer;
            }
        }
        for (const auto &buffer : buffers_contents_to_annotate) {
            // Return type is really 'void', but no way to represent that in our IR.
            // Precedent (from halide_print, etc) is to use Int(32) and ignore the result.
            Stmt mark_contents = Evaluate::make(
                Call::make(Int(32), "halide_msan_annotate_buffer_is_initialized", {buffer}, Call::Extern));
            if (!is_no_op(pre_call)) {
                pre_call = Block::make(pre_call, mark_contents);
            } else {
                pre_call = mark_contents;
            }
        }
        // Check the output buffer(s) from define_extern() calls to be sure they are fully initialized.
        for (const auto &p : buffers_to_check) {
            Expr buffer = p.first;
            string buf_name = p.second;
            Stmt check_contents = Evaluate::make(
                Call::make(Int(32), "halide_msan_check_buffer_is_initialized", {buffer, Expr(buf_name)}, Call::Extern));
            if (!is_no_op(post_call)) {
                post_call = Block::make(post_call, check_contents);
            } else {
                post_call = check_contents;
            }
        }
    }

    // Make the extern call
    Expr e = f.make_call_to_extern_definition(extern_call_args, target);

    // Check if it succeeded
    string result_name = unique_name('t');
    Expr result = Variable::make(Int(32), result_name);
    Expr error = Call::make(Int(32), "halide_error_extern_stage_failed",
                            {extern_name, result}, Call::Extern);
    Stmt check = AssertStmt::make(EQ::make(result, 0), error);

    if (!cropped_buffers.empty()) {
        // We need to check that all cropped buffers are non-null (since Call::buffer_crop can return nullptr)
        for (const auto &p : cropped_buffers) {
            Expr cropped = p.first;
            Expr cropped_u64 = reinterpret(UInt(64), cropped);
            Expr error = Call::make(Int(32), "halide_error_device_crop_failed", std::vector<Expr>(), Call::Extern);
            Stmt assertion = AssertStmt::make(cropped_u64 != 0, error);

            if (!is_no_op(pre_call)) {
                pre_call = Block::make(pre_call, assertion);
            } else {
                pre_call = assertion;
            }
        }

        // We need to clean up the temporary crops we made for the
        // outputs in case any of them have device allocations.
        vector<Expr> cleanup_args;

        // Make a struct with the buffers and their uncropped parents
        for (const auto &p : cropped_buffers) {
            // The cropped halide_buffer_t
            cleanup_args.push_back(p.first);
            // Its parent
            cleanup_args.push_back(p.second);
        }

        if (cropped_buffers.size() > 1) {
            // NULL-terminate it
            cleanup_args.push_back(make_zero(type_of<struct halide_buffer_t *>()));
        }

        Expr cleanup_struct = Call::make(Handle(),
                                         Call::make_struct,
                                         cleanup_args,
                                         Call::Intrinsic);

        // Insert cleanup before checking the result of the extern stage.
        string destructor_name = unique_name('d');
        const char *fn = (cropped_buffers.size() == 1 ? "_halide_buffer_retire_crop_after_extern_stage" : "_halide_buffer_retire_crops_after_extern_stage");
        Expr cleanup = Call::make(Int(32), fn, {cleanup_struct}, Call::Extern);
        check = Block::make(Evaluate::make(cleanup), check);
    }

    check = LetStmt::make(result_name, e, check);

    if (pre_call.defined()) {
        check = Block::make(pre_call, check);
    }

    for (const auto &let : lets) {
        check = LetStmt::make(let.first, let.second, check);
    }

    if (post_call.defined()) {
        check = Block::make(check, post_call);
    }

    Definition f_def_no_pred = f.definition().get_copy();
    f_def_no_pred.predicate() = const_true();
    return build_loop_nest(check, f.name() + ".s0.", -1, f, f_def_no_pred);
}

// A schedule may include explicit bounds on some dimension. This
// injects assertions that check that those bounds are sufficiently
// large to cover the inferred bounds required.
Stmt inject_explicit_bounds(Stmt body, Function func) {
    const FuncSchedule &s = func.schedule();
    for (size_t stage = 0; stage <= func.updates().size(); stage++) {
        for (const auto &entry : s.bounds()) {
            Bound b = entry.second;
            string prefix = func.name() + ".s" + std::to_string(stage) + "." + b.var;
            string min_name = prefix + ".min_unbounded";
            string max_name = prefix + ".max_unbounded";
            Expr min_var = Variable::make(Int(32), min_name);
            Expr max_var = Variable::make(Int(32), max_name);
            if (!b.min.defined()) {
                b.min = min_var;
            }
            if (!b.extent.defined()) {
                // This is just a bounds alignment, which always expands the region computed.
                continue;
            }

            Expr max_val = (b.extent + b.min) - 1;
            Expr min_val = b.min;

            Expr check = (min_val <= min_var) && (max_val >= max_var);
            Expr error_msg = Call::make(Int(32), "halide_error_explicit_bounds_too_small",
                                        {b.var, func.name(), min_val, max_val, min_var, max_var},
                                        Call::Extern);
            body = Block::make(AssertStmt::make(check, error_msg), body);
        }
    }

    return body;
}

class IsUsedInStmt : public IRVisitor {
    const string &func;

    using IRVisitor::visit;

    void visit(const Call *op) override {
        IRVisitor::visit(op);
        if (op->name == func) {
            result = true;
        }
    }

    // A reference to the function's buffers counts as a use
    void visit(const Variable *op) override {
        if (op->type.is_handle() &&
            starts_with(op->name, func + ".") &&
            ends_with(op->name, ".buffer")) {
            result = true;
        }
    }

public:
    bool result = false;
    explicit IsUsedInStmt(const Function &f)
        : func(f.name()) {
    }
};

// Check if function 'f' is ever used in Stmt 's'.
bool function_is_used_in_stmt(const Function &f, const Stmt &s) {
    IsUsedInStmt is_called(f);
    s.accept(&is_called);
    return is_called.result;
}

class IsRealizedInStmt : public IRVisitor {
    const string &func;

    using IRVisitor::visit;

    void visit(const Realize *op) override {
        IRVisitor::visit(op);
        result = result || (op->name == func);
    }

public:
    bool result = false;

    explicit IsRealizedInStmt(const Function &f)
        : func(f.name()) {
    }
};

// Check if function 'f' is already realized in Stmt 's'.
bool function_is_already_realized_in_stmt(const Function &f, const Stmt &s) {
    IsRealizedInStmt is_realized(f);
    s.accept(&is_realized);
    return is_realized.result;
}

class InjectStmt : public IRMutator {
public:
    const Stmt &injected_stmt;
    bool found_level = false;
    const LoopLevel &level;

    InjectStmt(const Stmt &s, const LoopLevel &level)
        : injected_stmt(s), level(level) {
    }

private:
    using IRMutator::visit;

    Stmt visit(const For *for_loop) override {
        Stmt body = mutate(for_loop->body);

        if (level.match(for_loop->name)) {
            body = Block::make(body, injected_stmt);
            found_level = true;
        }

        if (body.same_as(for_loop->body)) {
            return for_loop;
        } else {
            return for_loop->with(for_loop->min, for_loop->max, body);
        }
    }
};

// Inject 'injected' into 'root' at 'level'.
Stmt inject_stmt(Stmt root, Stmt injected, const LoopLevel &level) {
    if (!root.defined()) {
        return injected;
    }
    if (!injected.defined()) {
        return root;
    }
    if (level.is_inlined() || level.is_root()) {
        return Block::make(root, injected);
    }
    InjectStmt injector(injected, level);
    root = injector(root);
    internal_assert(injector.found_level);
    return root;
}

// Collect all let stmts that define the loop min, max, and extent.
class CollectBounds : public IRVisitor {
public:
    template<typename T>
    static map<string, Interval> collect_bounds(const T &node) {
        CollectBounds bounds;
        node.accept(&bounds);
        return bounds.bounds;
    }

private:
    map<string, Interval> bounds;

    using IRVisitor::visit;

    void visit(const For *op) override {
        bounds.emplace(op->name, Interval{op->min, op->max});
        IRVisitor::visit(op);
    }
};

// Rename a loop var in a compute_with cluster to include '.fused.', to
// disambiguate its bounds from the original loop bounds. The '.fused.' token is
// injected somewhere that's not going to change the results of var_name_match,
// so that it's unchanged as a scheduling point.
string fused_name(const string &var) {
    size_t last_dot = var.rfind('.');
    internal_assert(last_dot != string::npos);
    return var.substr(0, last_dot) + ".fused." + var.substr(last_dot + 1);
}

// The bounds of every loop exist in 'replacements' should be replaced. The
// loop is also renamed by adding '.fused' in the original name before the
// variable name.
Stmt substitute_fused_bounds(Stmt s, const map<string, Interval> &replacements) {
    if (!s.defined() || replacements.empty()) {
        return s;
    }

    class SubstituteFusedBounds : public IRMutator {
        const map<string, Interval> &replacements;

        using IRMutator::visit;

        Stmt visit(const For *op) override {
            auto it = replacements.find(op->name);
            if (it == replacements.end()) {
                return IRMutator::visit(op);
            }
            const Interval &i = it->second;

            Stmt body = mutate(op->body);

            string new_var = fused_name(op->name);

            ForType for_type = op->for_type;
            DeviceAPI device_api = op->device_api;
            if (equal(i.min, i.max)) {
                // This is the child loop of a fused group. The real loop of the
                // fused group is the loop of the parent function of the fused
                // group. This child loop is just a scheduling point, and should
                // never be a device transition, so we rewrite it to be a simple
                // serial loop of extent 1."
                for_type = ForType::Serial;
                device_api = DeviceAPI::None;
            }

            Stmt stmt = For::make(new_var, i.min, i.max,
                                  for_type, op->partition_policy,
                                  device_api, body);

            // Replace any reference to the old loop name with the new one.
            stmt = substitute(op->name, Variable::make(Int(32), new_var), stmt);
            return stmt;
        }

    public:
        explicit SubstituteFusedBounds(const map<string, Interval> &r)
            : replacements(r) {
        }
    } subs(replacements);

    return subs(s);
}

// Add letstmts inside each parent loop that define the corresponding child loop
// vars as equal to it. Bounds inference might need a child loop var.
Stmt add_loop_var_aliases(Stmt s, const map<string, set<string>> &loop_var_aliases) {
    if (!s.defined() || loop_var_aliases.empty()) {
        return s;
    }

    class AddLoopVarAliases : public IRMutator {
        const map<string, set<string>> &loop_var_aliases;

        using IRMutator::visit;

        Stmt visit(const For *op) override {
            auto it = loop_var_aliases.find(op->name);
            if (it == loop_var_aliases.end()) {
                return IRMutator::visit(op);
            }

            Expr var = Variable::make(Int(32), op->name);
            Stmt body = mutate(op->body);
            for (const string &alias : it->second) {
                body = LetStmt::make(alias, var, body);
            }

            return op->with(op->min, op->max, body);
        }

    public:
        explicit AddLoopVarAliases(const map<string, set<string>> &a)
            : loop_var_aliases(a) {
        }
    } add_aliases(loop_var_aliases);

    return add_aliases(s);
}

// Shift the iteration domain of a loop nest by some factor.
class ShiftLoopNest : public IRMutator {
    const map<string, Expr> &shifts;  // Add the shift factor to the old var

    using IRMutator::visit;

    Stmt visit(const For *op) override {
        Stmt stmt = IRMutator::visit(op);
        const auto &iter = shifts.find(op->name);
        if (iter != shifts.end()) {
            debug(5) << "...Shifting for loop \"" << op->name << "\" by " << iter->second << "\n";
            op = stmt.as<For>();
            internal_assert(op);
            Expr adjusted = Variable::make(Int(32), op->name) + iter->second;
            Stmt body = substitute(op->name, adjusted, op->body);
            stmt = op->with(op->min, op->max, body);
        }
        return stmt;
    }

public:
    explicit ShiftLoopNest(const map<string, Expr> &s)
        : shifts(s) {
    }

    template<typename T>
    static T apply_shift(const map<string, Expr> &shifts, const T &node) {
        if (shifts.empty()) {
            return node;
        }
        return ShiftLoopNest(shifts)(node);
    }
};

struct PlaceholderPrefetch {
    const string &name;
    const vector<Type> &types;
    const PrefetchDirective &prefetch;

    PlaceholderPrefetch(const string &name, const vector<Type> &types, const PrefetchDirective &prefetch)
        : name(name),
          types(types),
          prefetch(prefetch) {
    }
};

class InjectFunctionRealization : public IRMutator {
public:
    InjectFunctionRealization(const vector<Function> &funcs,
                              const vector<bool> &is_output_list,
                              const vector<LoopLevel> &inwards_levels,
                              const Target &target,
                              const map<string, Function> &env)
        : funcs(funcs),
          is_output_list(is_output_list),
          inwards_levels(inwards_levels),
          target(target),
          env(env),
          compute_level(funcs[0].schedule().compute_level()) {
    }

    bool found_compute_level() const {
        return _found_compute_level;
    }
    bool found_store_level() const {
        return _found_store_levels_for_funcs.size() == funcs.size();
    }
    bool found_hoist_storage_level() const {
        return _found_hoist_storage_levels_for_funcs.size() == funcs.size();
    }

    Stmt operator()(const Stmt &stmt) {
        Stmt s = IRMutator::operator()(stmt);
        if (target.has_feature(Target::Profile)) {
            for (size_t i = 0; i < funcs.size(); i++) {
                if (is_output_list[i]) {
                    // There is no realize node
                    s = declare_box(s, funcs[i], Call::declare_box_required_at_realization);
                }
                s = declare_box(s, funcs[i], Call::declare_box_required_at_root);
            }
        }
        return s;
    }

protected:
    bool _found_compute_level{};
    std::set<string> _found_store_levels_for_funcs;
    std::set<string> _found_hoist_storage_levels_for_funcs;

    using IRMutator::visit;

    // Emit a (intrin, name_arg, min_0, max_0, min_1, max_1, ...) Call
    // wrapping `stmt`. Used for declare_box_touched, which bounds
    // inference uses to know which Realize node is being touched. Its
    // first arg must be a Variable<Handle>(func.name()) — a reference
    // to the Realize-named buffer in scope — because passes that
    // substitute names of in-scope buffers (most notably box_touched
    // analysis itself) follow that name.
    Stmt declare_box(const Stmt &stmt, const Function &f, Call::IntrinsicOp intrin) {
        Expr name_arg;
        if (intrin == Call::declare_box_touched) {
            // This intrinsic refers to a property of a named object in scope
            // (the Realize node), so it carries a Variable: if that object
            // were renamed, the reference should follow it to the new name.
            name_arg = Variable::make(Handle(), f.name());
        } else {
            // The profiler markers (declare_box_required_at_root,
            // declare_stage) don't refer to anything in scope — the name is
            // just a user-friendly label for printing — so a StringImm
            // suffices, and also won't be caught by variable substitution.
            name_arg = Expr(f.name());
        }
        std::vector<Expr> args;
        args.reserve(2 * f.dimensions() + 1);
        args.push_back(std::move(name_arg));
        const std::vector<std::string> &var_names = f.args();
        for (int i = 0; i < f.dimensions(); i++) {
            std::string v = concat_strings(f.name(), ".s0.", var_names[i]);
            args.emplace_back(Variable::make(Int(32), v + ".min"));
            args.emplace_back(Variable::make(Int(32), v + ".max"));
        }
        Expr d = Call::make(Int(32), intrin, args, Call::Intrinsic);
        return Block::make(Evaluate::make(d), stmt);
    }

    Stmt visit(const For *for_loop) override {
        debug(3) << "Injecting " << funcs << " entering for-loop over " << for_loop->name << "\n";
        Stmt body = for_loop->body;

        // Dig through any placeholder prefetches
        vector<PlaceholderPrefetch> placeholder_prefetches;
        while (const auto *p = body.as<Prefetch>()) {
            placeholder_prefetches.emplace_back(p->name, p->types, p->prefetch);
            body = p->body;
        }

        // Dig through any let/if statements
        vector<pair<string, Expr>> containers;
        while (true) {
            if (const LetStmt *l = body.as<LetStmt>()) {
                const Call *promise_clamped = Call::as_intrinsic(l->value, {Call::promise_clamped});
                if (!promise_clamped && !is_pure(l->value)) {
                    // The consumer of the Func we're injecting may be an
                    // extern stage, which shows up in the IR as a let
                    // stmt with a side-effecty RHS. We need to take care
                    // not to blow past it and risk injecting the producer
                    // *after* the consumer. In general it seems unwise to
                    // reorder the computation of a Func past something
                    // side-effecty, so we stop here.
                    //
                    // An exception is that it's good to walk inside a
                    // promise_clamped intrinsic due to a GuardWithIf
                    // split. It's safe and produces cleaner IR.
                    break;
                }
                containers.emplace_back(l->name, l->value);
                body = l->body;
            } else if (const IfThenElse *i = body.as<IfThenElse>()) {
                if (!is_pure(i->condition) || i->else_case.defined()) {
                    break;
                }
                containers.emplace_back(std::string{}, i->condition);
                body = i->then_case;
            } else {
                break;
            }
        }

        // Fused pairs (compute_with) cannot have extern definitions. Thus this condition is only true when funcs
        // contains a single function to be lowered. Can't schedule extern things inside a vector for loop.
        if (funcs[0].has_extern_definition() &&
            funcs[0].schedule().compute_level().is_inlined() &&
            for_loop->for_type == ForType::Vectorized &&
            !function_is_already_realized_in_stmt(funcs[0], for_loop) &&
            function_is_used_in_stmt(funcs[0], for_loop)) {

            // If we're trying to inline an extern function, schedule it here and bail out
            debug(2) << "Injecting realization of " << funcs[0].name() << " around node " << Stmt(for_loop) << "\n";

            Stmt stmt = build_realize(build_pipeline_group(for_loop), funcs[0], is_output_list[0]);
            _found_compute_level = true;
            _found_store_levels_for_funcs.insert(funcs[0].name());
            _found_hoist_storage_levels_for_funcs.insert(funcs[0].name());
            return stmt;
        }

        body = mutate(body);

        if (compute_level.match(for_loop->name)) {
            debug(3) << "Found compute level at " << for_loop->name << "\n";
            body = build_pipeline_group(body);
            _found_compute_level = true;
        }

        if (_found_compute_level) {
            for (size_t i = 0; i < funcs.size(); i++) {
                if (funcs[i].schedule().store_level().match(for_loop->name)) {
                    debug(3) << "Found store level for " << funcs[i].name() << " at " << for_loop->name << "\n";
                    body = build_realize_function_from_group(body, i);
                    _found_store_levels_for_funcs.insert(funcs[i].name());
                }
            }
            for (const auto &func : funcs) {
                if (func.schedule().hoist_storage_level().match(for_loop->name)) {
                    debug(3) << "Found hoist storage level for " << func.name() << " at " << for_loop->name << "\n";
                    if (func.schedule().hoist_storage_level() != func.schedule().store_level()) {
                        body = HoistedStorage::make(func.name(), body);
                    } else {
                    }
                    _found_hoist_storage_levels_for_funcs.insert(func.name());
                }
            }
        }

        if (target.has_feature(Target::Profile)) {
            for (size_t i = 0; i < funcs.size(); i++) {
                // Levels for funcs with no further-in site are left unlocked;
                // only locked ones are defined and safe to inspect.
                if (inwards_levels[i].locked() &&
                    inwards_levels[i].defined() &&
                    inwards_levels[i].match(for_loop->name)) {
                    body = declare_box(body, funcs[i], Call::declare_box_required_inwards);
                }
            }
        }

        // Reinstate the let/if statements
        for (const auto &[var, value] : reverse_view(containers)) {
            if (var.empty()) {
                body = IfThenElse::make(value, body);
            } else {
                body = LetStmt::make(var, value, body);
            }
        }

        // Reinstate the placeholder prefetches
        for (size_t i = placeholder_prefetches.size(); i > 0; i--) {
            body = Prefetch::make(placeholder_prefetches[i - 1].name,
                                  placeholder_prefetches[i - 1].types,
                                  Region(),
                                  placeholder_prefetches[i - 1].prefetch,
                                  const_true(),
                                  body);
        }

        // Skips pointless allocation
        if (body.same_as(for_loop->body)) {
            return for_loop;
        } else {
            return for_loop->with(for_loop->min, for_loop->max, body);
        }
    }

    // If we're an inline update or extern, we may need to inject a realization around
    // the Provide node (or a Provide node surrounded by an Atomic).
    Stmt inline_to_provide(const std::string &provide_name, Stmt provide_op) {
        // none of the functions in a fused group can be inlined, so this will only
        // happen when we're lowering a single func.
        if (provide_name != funcs[0].name() &&
            !funcs[0].is_pure() &&
            funcs[0].schedule().compute_level().is_inlined() &&
            function_is_used_in_stmt(funcs[0], provide_op)) {

            // Prefix all calls to func in op
            Stmt stmt = build_realize(build_pipeline_group(provide_op), funcs[0], is_output_list[0]);
            _found_compute_level = true;
            _found_store_levels_for_funcs.insert(funcs[0].name());
            _found_hoist_storage_levels_for_funcs.insert(funcs[0].name());
            return stmt;
        }

        return provide_op;
    }

    Stmt visit(const Provide *op) override {
        return inline_to_provide(op->name, op);
    }

    Stmt visit(const Atomic *op) override {
        return inline_to_provide(op->producer_name, op);
    }

private:
    const vector<Function> &funcs;
    const vector<bool> &is_output_list;
    const vector<LoopLevel> &inwards_levels;
    const Target &target;
    const map<string, Function> &env;
    const LoopLevel &compute_level;

    Stmt build_realize(Stmt s, const Function &func, bool is_output) {
        if (func.has_extern_definition()) {
            // Add an annotation to let bounds inference know that
            // this will write to the entire bounds required.
            s = declare_box(s, func, Call::declare_box_touched);
        }

        if (!is_output) {
            Region bounds;
            const string &name = func.name();
            const vector<string> &func_args = func.args();
            for (int i = 0; i < func.dimensions(); i++) {
                string min_name = concat_strings(name, ".", func_args[i], ".min_realized");
                string extent_name = concat_strings(name, ".", func_args[i], ".extent_realized");
                Expr min = Variable::make(Int(32), min_name);
                Expr extent = Variable::make(Int(32), extent_name);
                bounds.emplace_back(min, extent);
            }

            s = Realize::make(name, func.output_types(), func.schedule().memory_type(), bounds, const_true(), s);
            if (target.has_feature(Target::Profile)) {
                s = declare_box(s, func, Call::declare_box_required_at_realization);
            }
        }

        // This is also the point at which we inject explicit bounds
        // for this realization.
        return inject_explicit_bounds(s, func);
    }

    Stmt build_realize_function_from_group(Stmt s, int func_index) {
        if (function_is_already_realized_in_stmt(funcs[func_index], s)) {
            return s;
        }
        if (function_is_used_in_stmt(funcs[func_index], s) || is_output_list[func_index]) {
            s = build_realize(s, funcs[func_index], is_output_list[func_index]);
        }

        return s;
    }

    // Compute the shift factor required to align iteration of
    // a function stage with its fused parent loop nest.
    void compute_shift_factor(const Function &f, const string &prefix, const Definition &def,
                              map<string, Interval> &bounds, map<string, Expr> &shifts) {
        if (!def.defined()) {
            return;
        }

        const vector<Dim> &dims = def.schedule().dims();  // From inner to outer
        const LoopLevel &fuse_level = def.schedule().fuse_level().level;
        const map<string, LoopAlignStrategy> &align_strategy = def.schedule().fuse_level().align;

        if (fuse_level.is_inlined() || fuse_level.is_root()) {
            return;
        }

        int start_fuse;
        {
            const auto &iter = std::find_if(dims.begin(), dims.end(),
                                            [&fuse_level](const Dim &d) {
                                                return var_name_match(d.var, fuse_level.var().name());
                                            });
            internal_assert(iter != dims.end());
            start_fuse = (int)(iter - dims.begin());
        }

        int fused_vars_num = dims.size() - start_fuse - 1;

        const auto &env_iter = env.find(fuse_level.func());
        internal_assert(env_iter != env.end());
        const auto &parent_func = env_iter->second;

        const auto &parent_def = (fuse_level.stage_index() == 0) ? parent_func.definition() : parent_func.update(fuse_level.stage_index() - 1);
        const vector<Dim> &parent_dims = parent_def.schedule().dims();

        for (int i = start_fuse; i < (int)dims.size() - 1; ++i) {
            const string &var = dims[i].var;
            Expr shift_val;
            auto iter = align_strategy.begin();
            for (; iter != align_strategy.end(); ++iter) {
                if (var_name_match(var, iter->first)) {
                    break;
                }
            }

            if ((iter == align_strategy.end()) ||
                (iter->second == LoopAlignStrategy::NoAlign) ||
                (iter->second == LoopAlignStrategy::Auto)) {
                continue;
            }

            string parent_prefix = fuse_level.func() + ".s" + std::to_string(fuse_level.stage_index()) + ".";
            int parent_var_index = (i - start_fuse) + (int)parent_dims.size() - 1 - fused_vars_num;
            internal_assert(parent_var_index >= 0);
            string parent_var = parent_dims[parent_var_index].var;

            auto it = bounds.find(prefix + var);
            internal_assert(it != bounds.end());

            if (iter->second == LoopAlignStrategy::AlignStart) {
                auto parent_min = bounds.find(parent_prefix + parent_var);
                internal_assert(parent_min != bounds.end());
                shift_val = parent_min->second.min - it->second.min;
            } else {
                auto parent_max = bounds.find(parent_prefix + parent_var);
                internal_assert(parent_max != bounds.end());
                shift_val = parent_max->second.max - it->second.max;
            }

            internal_assert(shift_val.defined());
            shifts.emplace(prefix + var, simplify(-shift_val));
            it->second.min = simplify(shift_val + it->second.min);
            it->second.max = simplify(shift_val + it->second.max);
        }
    }

    Stmt build_produce_definition(const Function &f, const string &prefix, const Definition &def, bool is_update,
                                  map<string, Interval> &replacements,
                                  vector<pair<string, Expr>> &add_lets,
                                  map<string, set<string>> &aliases) {
        const vector<Dim> &dims = def.schedule().dims();  // From inner to outer
        const LoopLevel &fuse_level = def.schedule().fuse_level().level;

        size_t start_fuse = dims.size();
        if (!fuse_level.is_inlined() && !fuse_level.is_root()) {
            const auto &iter = std::find_if(dims.begin(), dims.end(),
                                            [&fuse_level](const Dim &d) {
                                                return var_name_match(d.var, fuse_level.var().name());
                                            });
            internal_assert(iter != dims.end());
            start_fuse = (size_t)(iter - dims.begin());
        }

        // The bounds of the child fused loops should be replaced to refer to the
        // parent fused loop. Here, we are only collecting the ones we should
        // replace. The actual replacement is done later.
        for (const FusedPair &pair : def.schedule().fused_pairs()) {
            const auto &f2_it = env.find(pair.func_2);
            internal_assert(f2_it != env.end());
            const vector<Dim> &dims_2 =
                (pair.stage_2 == 0) ? f2_it->second.definition().schedule().dims() : f2_it->second.update((int)(pair.stage_2 - 1)).schedule().dims();

            const auto &iter = std::find_if(dims.begin(), dims.end(),
                                            [&pair](const Dim &d) { return var_name_match(d.var, pair.var_name); });
            internal_assert(iter != dims.end());
            start_fuse = std::min(start_fuse, (size_t)(iter - dims.begin()));
            // Should ignore the __outermost dummy dimension.
            for (size_t i = (size_t)(iter - dims.begin()); i < dims.size() - 1; ++i) {
                string var_orig = pair.func_1 + ".s" + std::to_string(pair.stage_1) + "." + dims[i].var;
                Expr val = Variable::make(Int(32), var_orig);

                int dim2_idx = (int)(dims_2.size() - (dims.size() - i));
                internal_assert(dim2_idx < (int)dims_2.size());
                string var = pair.func_2 + ".s" + std::to_string(pair.stage_2) + "." + dims_2[dim2_idx].var;

                replacements.emplace(var, Interval::single_point(val));

                string var_fused = fused_name(var_orig);
                aliases[var_fused].emplace(std::move(var_orig));
                aliases[var_fused].emplace(std::move(var));
            }
        }

        Stmt produce = build_provide_loop_nest(env, prefix, f, def, (int)(start_fuse), is_update);

        // Strip off the containing lets. The bounds of the parent fused loop
        // (i.e. the union bounds) might refer to them, so we need to move them
        // to the topmost position.
        produce = peel_lets(produce, &add_lets);

        // Only one branch runs at a time, so a single trailing fence
        // after the whole (specialized) production is equivalent to,
        // and simpler than, fencing inside each branch individually.
        if (any_specialization_requests_streaming(def)) {
            Expr fence = Call::make(Int(32), Call::stream_store_fence, {}, Call::Intrinsic);
            produce = Block::make(produce, Evaluate::make(fence));
        }

        return produce;
    }

    void collect_all_dependence_helper(const string &prefix, const Definition &def, const FusedPair &p,
                                       vector<FusedPair> &dependence, set<string> &visited) {
        visited.insert(prefix);
        dependence.push_back(p);
        for (const FusedPair &pair : def.schedule().fused_pairs()) {
            const auto &iter = env.find(pair.func_2);
            internal_assert(iter != env.end());
            const Function &f = iter->second;
            string prefix_2 = pair.func_2 + ".s" + std::to_string(pair.stage_2) + "." + pair.var_name;
            if (visited.find(prefix_2) == visited.end()) {
                const Definition &def_2 = (pair.stage_2 == 0) ? f.definition() : f.update((int)(pair.stage_2 - 1));
                collect_all_dependence_helper(prefix_2, def_2, pair, dependence, visited);
            }
        }
    }

    // Collect all fused pairs that directly/indirectly related to 'def'
    vector<FusedPair> collect_all_dependence(const Definition &def) {
        set<string> visited;
        vector<FusedPair> dependence;

        for (const FusedPair &pair : def.schedule().fused_pairs()) {
            const auto &iter = env.find(pair.func_2);
            internal_assert(iter != env.end());
            const Function &f = iter->second;
            string prefix = pair.func_2 + ".s" + std::to_string(pair.stage_2) + "." + pair.var_name;
            if (visited.find(prefix) == visited.end()) {
                const Definition &def_2 = (pair.stage_2 == 0) ? f.definition() : f.update((int)(pair.stage_2 - 1));
                collect_all_dependence_helper(prefix, def_2, pair, dependence, visited);
            }
        }
        return dependence;
    }

    // Replace the bounds of the parent fused loop (i.e. the first one to be
    // realized in the group) with union of the bounds of the fused group.
    Stmt replace_parent_bound_with_union_bound(const string &func, int stage,
                                               const Definition &def, Stmt produce,
                                               const map<string, Interval> &bounds,
                                               map<string, Interval> &replacements) {

        if (def.schedule().fused_pairs().empty()) {
            return produce;
        }

        const vector<Dim> &dims = def.schedule().dims();  // From inner to outer

        vector<FusedPair> dependence = collect_all_dependence(def);

        // Compute the union of the bounds of the fused loops.
        for (const FusedPair &pair : dependence) {
            const auto &f2_it = env.find(pair.func_2);
            internal_assert(f2_it != env.end());
            const vector<Dim> &dims_2 =
                (pair.stage_2 == 0) ? f2_it->second.definition().schedule().dims() :
                                      f2_it->second.update((int)(pair.stage_2 - 1)).schedule().dims();

            const auto &iter = std::find_if(dims.begin(), dims.end(),
                                            [&pair](const Dim &d) { return var_name_match(d.var, pair.var_name); });
            internal_assert(iter != dims.end());

            // Should ignore the __outermost dummy dimension.
            for (size_t i = (size_t)(iter - dims.begin()); i < dims.size() - 1; ++i) {
                // The child's dim might have slightly different name from
                // the parent, e.g. y.yi and yi.
                int dim2_idx = (int)(dims_2.size() - (dims.size() - i));
                internal_assert(dim2_idx < (int)dims_2.size());
                string var_1 = func + ".s" + std::to_string(stage) +
                               "." + dims[i].var;

                string var_2 = pair.func_2 + ".s" + std::to_string(pair.stage_2) +
                               "." + dims_2[dim2_idx].var;

                Interval i_1;
                Interval i_2 = bounds.find(var_2)->second;

                const auto &it = replacements.find(var_1);
                if (it == replacements.end()) {
                    i_1 = bounds.find(var_1)->second;
                } else {
                    i_1 = it->second;
                }

                // Extent is computed from min/max, so we don't find() it earlier.
                replacements[var_1] = Interval{simplify(min(i_1.min, i_2.min)),
                                               simplify(max(i_1.max, i_2.max))};
            }
        }

        // Now, replace the bounds of the parent fused loops with the union
        // bounds.
        for (const auto &spec : def.specializations()) {
            produce = replace_parent_bound_with_union_bound(func, stage, spec.definition, produce, bounds, replacements);
        }

        return produce;
    }

    Stmt replace_parent_bound_with_union_bound(const Function &f, Stmt produce,
                                               const map<string, Interval> &bounds) {
        map<string, Interval> replacements;

        int stage = 0;
        produce = replace_parent_bound_with_union_bound(f.name(), stage++, f.definition(), produce, bounds, replacements);
        for (const Definition &def : f.updates()) {
            produce = replace_parent_bound_with_union_bound(f.name(), stage++, def, produce, bounds, replacements);
        }
        produce = substitute_fused_bounds(produce, replacements);

        return produce;
    }

    Stmt build_pipeline_group(Stmt consumer) {
        size_t num_skipped = 0;
        for (size_t i = 0; i < funcs.size(); ++i) {
            bool should_skip = function_is_already_realized_in_stmt(funcs[i], consumer) ||
                               !(function_is_used_in_stmt(funcs[i], consumer) || is_output_list[i]);
            if (should_skip) {
                num_skipped += 1;
            }
        }

        if (num_skipped == funcs.size()) {
            // All producers are skipped.
            return consumer;
        }

        user_assert(num_skipped == 0) << "Fused groups must either be entirely used or unused\n";

        // Order of the stages for building produce definitions.
        vector<pair<Function, int>> stage_order;
        // Inverse map from function name to the index.
        map<string, int> func_name_to_index;
        // Contains a number of dependencies which need to go first for a given stage of the function.
        vector<vector<int>> stage_dependencies(funcs.size());

        // Holds the index of the function stage.
        struct FuncStageIndex {
            int func_index;
            int stage_index;
        };

        // Adjacency list of dependencies. The structure is [func_index, stage_index, vector of the edges],
        // where edge is the index of the other function stage.
        vector<vector<vector<FuncStageIndex>>> adj_list(funcs.size());

        // Initialize data structures.
        for (size_t i = 0; i < funcs.size(); i++) {
            stage_dependencies[i].resize(1 + funcs[i].updates().size(), 0);
            adj_list[i].resize(1 + funcs[i].updates().size());
            func_name_to_index[funcs[i].name()] = i;
        }

        // Figure out dependencies between the stages.
        for (size_t i = 0; i < funcs.size(); i++) {
            auto prev_level = funcs[i].definition().schedule().fuse_level().level;
            {
                const auto &level = funcs[i].definition().schedule().fuse_level().level;
                if (!level.is_root() && !level.is_inlined()) {
                    stage_dependencies[i][0]++;
                    adj_list[func_name_to_index[level.func()]][level.stage_index()].push_back({(int)i, 0});
                }
            }
            for (size_t j = 0; j < funcs[i].updates().size(); ++j) {
                const auto &level = funcs[i].updates()[j].schedule().fuse_level().level;
                if (!level.is_root() && !level.is_inlined()) {
                    stage_dependencies[i][j + 1]++;
                    adj_list[func_name_to_index[level.func()]][level.stage_index()].push_back({(int)i, (int)j + 1});

                    // Let say that we have a stage f.update(p), which is scheduled to be computed_with
                    // another stage g.update(q) (like f.update(p).compute_with(g.update(q), var)).
                    // This means that the loop for f.update(p) will be injected into the loop for g.update(q).
                    // Given that, for this to be correct, all stages of f up until (p - 1) must come
                    // before g.update(q).
                    // However, there is a special case here when two or more consecutive stages are computed
                    // with the same stage. In this case, we won't be adding back edge to avoid creating cyclic
                    // dependency.
                    if (!(prev_level.func() == level.func() && prev_level.stage_index() == level.stage_index())) {
                        for (size_t k = 0; k < j + 1; k++) {
                            stage_dependencies[func_name_to_index[level.func()]][level.stage_index()]++;
                            adj_list[i][k].push_back({func_name_to_index[level.func()], level.stage_index()});
                        }
                    }
                    prev_level = level;
                }
            }
        }

        size_t complete_count = 0;
        vector<size_t> stage_index(funcs.size());
        // This basically computes topological order, but exploits the fact that stages of the function
        // form linear order. Basically, we have a set of indices that point to the current stages
        // for each of the functions and should be considered as a next stage in the general order. They
        // are added to the order, only if all of their dependencies have been added already.
        while (complete_count < funcs.size()) {
            bool progress_made = false;
            for (size_t i = 0; i < funcs.size(); i++) {
                // We already added all stages of this function, so proceed to the next function.
                if (stage_index[i] == stage_dependencies[i].size()) {
                    continue;
                }
                // Proceed as far as we can, so stages of the same function are bundled together.
                while (stage_index[i] < stage_dependencies[i].size()) {
                    if (stage_dependencies[i][stage_index[i]] > 0) {
                        break;
                    }
                    // Now that we are going to add a stage to the order, go over dependent nodes
                    // and decrease their dependency count.
                    for (auto &edge : adj_list[i][stage_index[i]]) {
                        internal_assert(stage_dependencies[edge.func_index][edge.stage_index] > 0);
                        stage_dependencies[edge.func_index][edge.stage_index]--;
                    }
                    stage_order.emplace_back(funcs[i], stage_index[i]);
                    stage_index[i]++;
                    progress_made = true;
                }
                if (stage_index[i] == stage_dependencies[i].size()) {
                    complete_count++;
                }
            }
            // Make sure that we made some progress, otherwise there is a cyclic dependency.
            if (!progress_made) {
                std::stringstream ss;
                ss << "There is a cycle inside of the fused group: \n";
                for (size_t i = 0; i < funcs.size(); i++) {
                    if (stage_index[i] == stage_dependencies[i].size()) {
                        continue;
                    }
                    ss << funcs[i].name() << ".s" << stage_index[i] << "has " << stage_dependencies[i][stage_index[i]]
                       << "unsatisfied dependencies; \n";
                }
                user_assert(progress_made) << ss.str();
            }
        }

        // Build the loops.
        Stmt producer;
        map<string, Interval> replacements;
        vector<pair<string, Expr>> add_lets;
        map<string, set<string>> aliases;

        for (const auto &func_stage : stage_order) {
            const auto &f = func_stage.first;

            if (f.has_extern_definition() && (func_stage.second == 0)) {
                const Stmt &produce_def = Internal::build_extern_produce(env, f, target);
                producer = inject_stmt(producer, produce_def, LoopLevel::inlined().lock());
                continue;
            }

            string def_prefix = f.name() + ".s" + std::to_string(func_stage.second) + ".";
            const auto &def = (func_stage.second == 0) ? f.definition() : f.updates()[func_stage.second - 1];

            Stmt produce_def = build_produce_definition(f, def_prefix, def, func_stage.second > 0,
                                                        replacements, add_lets, aliases);
            if (target.has_feature(Target::Profile)) {
                // Mark the start of this Func's stage so InjectCounters can
                // distinguish pure-def stores from update-def stores even
                // when there's no surrounding For loop with a stage-named
                // var to key off (zero-dimensional or fully-unrolled Funcs,
                // or stages of Funcs whose pure def has no Vars).
                Expr marker = Call::make(Int(32), Call::declare_stage,
                                         {Expr(f.name()),
                                          make_const(Int(32), func_stage.second)},
                                         Call::Intrinsic);
                produce_def = Block::make(Evaluate::make(marker), produce_def);
            }
            producer = inject_stmt(producer, produce_def, def.schedule().fuse_level().level);
        }

        internal_assert(producer.defined());

        // Rewrap the loop in the containing lets.
        producer = rewrap_all_lets(producer, add_lets);

        // The original bounds of the loop nests (without any loop-fusion)
        auto bounds = CollectBounds::collect_bounds(producer);

        // Compute the shift factors based on the alignment strategies
        // starting from the parent (root loop) to the children. The root
        // loop bounds should remain unchanged.
        map<string, Expr> shifts;
        for (auto i = funcs.size(); i-- > 0;) {
            const auto &func = funcs[i];
            compute_shift_factor(func, func.name() + ".s0.", func.definition(), bounds, shifts);
            for (size_t j = 0; j < func.updates().size(); ++j) {
                string prefix = func.name() + ".s" + std::to_string(j + 1) + ".";
                compute_shift_factor(func, prefix, func.updates()[j], bounds, shifts);
            }
        }
        // Shift the loops.
        producer = ShiftLoopNest::apply_shift(shifts, producer);

        // Replace all the child fused loops with the appropriate bounds
        // (i.e. the min/max should refer to the parent loop vars and the
        // extent should be one).
        producer = substitute_fused_bounds(producer, replacements);

        // Replace the bounds of parent fused loop with union of bounds of
        // the fused loops.
        Function group_parent = funcs.back();
        producer = replace_parent_bound_with_union_bound(funcs.back(), producer, bounds);

        // Define the old loop var names as equal to the corresponding parent
        // fused loop var. Bounds inference might refer directly to the original
        // loop vars.
        producer = add_loop_var_aliases(producer, aliases);

        // Add the producer nodes.
        for (const auto &i : funcs) {
            producer = ProducerConsumer::make_produce(i.name(), producer);
            if (target.has_feature(Target::Profile)) {
                // Marker sits *outside* the Produce node so the parent
                // producer_id is in scope (not the Func's own id), but inside
                // any surrounding loops so it accumulates per production.
                producer = declare_box(producer, i, Call::declare_box_required_at_production);
            }
        }

        // Add the consumer nodes.
        for (size_t i = 0; i < funcs.size(); i++) {
            if (!is_output_list[i]) {
                consumer = ProducerConsumer::make_consume(funcs[i].name(), consumer);
            }
        }

        if (is_no_op(consumer)) {
            // For the very first output to be scheduled, the consumer
            // Stmt can be a no-op. No point in preserving it.
            return producer;
        } else {
            return Block::make(producer, consumer);
        }
    }
};

class ComputeLegalSchedules : public IRVisitor {
public:
    struct Site {
        bool is_parallel, is_gpu_block;
        LoopLevel loop_level;
    };
    vector<Site> sites_allowed;
    bool found = false;

    ComputeLegalSchedules(Function f, const map<string, Function> &env)
        : func(std::move(f)), env(env) {
    }

private:
    using IRVisitor::visit;

    vector<Site> sites;
    Function func;

    const map<string, Function> &env;

    void visit(const For *f) override {
        size_t first_dot = f->name.find('.');
        size_t last_dot = f->name.rfind('.');
        internal_assert(first_dot != string::npos && last_dot != string::npos);
        string func = f->name.substr(0, first_dot);
        string var = f->name.substr(last_dot + 1);
        LoopLevel loop_level;
        if (func.empty()) {
            internal_assert(!var.empty());
            loop_level = LoopLevel::root();
        } else {
            auto it = env.find(func);
            internal_assert(it != env.end()) << "Unable to find Function " << func << " in env (Var = " << var << ")\n";
            loop_level = LoopLevel(it->second, Var(var));
        }
        // Since we are now in the lowering phase, we expect all LoopLevels to be locked;
        // thus any new ones we synthesize we must explicitly lock.
        loop_level.lock();
        const bool is_gpu_block = (f->for_type == ForType::GPUBlock);
        sites.push_back({f->is_parallel(), is_gpu_block, loop_level});

        f->min.accept(this);
        f->max.accept(this);
        f->body.accept(this);

        sites.pop_back();
    }

    void register_use() {
        if (!found) {
            found = true;
            sites_allowed = sites;
        } else {
            vector<Site> common_sites;

            // Take the common sites between sites and sites_allowed
            for (const Site &s1 : sites) {
                for (const Site &s2 : sites_allowed) {
                    if (s1.loop_level.match(s2.loop_level)) {
                        common_sites.push_back(s1);
                        break;
                    }
                }
            }

            sites_allowed.swap(common_sites);
        }
    }

    void visit(const Call *c) override {
        IRVisitor::visit(c);

        if (c->name == func.name()) {
            register_use();
        }
    }

    void visit(const Variable *v) override {
        if (v->type.is_handle() &&
            starts_with(v->name, func.name() + ".") &&
            ends_with(v->name, ".buffer")) {
            register_use();
        }
    }
};

string schedule_to_source(const Function &f, const LoopLevel &store_at, const LoopLevel &compute_at) {
    std::ostringstream ss;
    ss << f.name();
    if (compute_at.is_inlined()) {
        ss << ".compute_inline()";
    } else {
        if (!store_at.match(compute_at)) {
            if (store_at.is_root()) {
                ss << ".store_root()";
            } else {
                string store_var_name = store_at.var().name();
                if (store_var_name == Var::outermost().name()) {
                    store_var_name = "Var::outermost()";
                }
                ss << ".store_at(" << store_at.func() << ", " << store_var_name << ")";
            }
        }
        if (compute_at.is_root()) {
            ss << ".compute_root()";
        } else {
            string compute_var_name = compute_at.var().name();
            if (compute_var_name == Var::outermost().name()) {
                compute_var_name = "Var::outermost()";
            }
            ss << ".compute_at(" << compute_at.func() << ", " << compute_var_name << ")";
        }
    }
    ss << ";";
    return ss.str();
}

class StmtUsesFunc : public IRVisitor {
    using IRVisitor::visit;
    const string &func;
    void visit(const Call *op) override {
        if (op->name == func) {
            result = true;
        }
        IRVisitor::visit(op);
    }
    void visit(const Variable *op) override {
        if (op->type.is_handle() &&
            starts_with(op->name, func + ".") &&
            ends_with(op->name, ".buffer")) {
            result = true;
        }
        IRVisitor::visit(op);
    }

public:
    bool result = false;
    explicit StmtUsesFunc(const string &f)
        : func(f) {
    }
};

class PrintUsesOfFunc : public IRVisitor {
    using IRVisitor::visit;

    int indent = 1;
    string func, caller;
    bool last_print_was_ellipsis = false;
    std::ostream &stream;

    Indentation get_indent() const {
        return Indentation{indent};
    }

    void visit(const For *op) override {
        if (ends_with(op->name, Var::outermost().name()) ||
            ends_with(op->name, LoopLevel::root().lock().to_string())) {
            IRVisitor::visit(op);
        } else {

            int old_indent = indent;

            StmtUsesFunc uses(func);
            op->body.accept(&uses);
            if (!uses.result) {
                if (!last_print_was_ellipsis) {
                    stream << get_indent() << "...\n";
                    last_print_was_ellipsis = true;
                }
            } else {
                stream << get_indent() << "for " << op->name << ":\n";
                last_print_was_ellipsis = false;
                indent++;
            }

            IRVisitor::visit(op);
            indent = old_indent;
        }
    }

    void visit(const ProducerConsumer *op) override {
        if (op->is_producer) {
            string old_caller = caller;
            caller = op->name;
            op->body.accept(this);
            caller = old_caller;
        } else {
            IRVisitor::visit(op);
        }
    }

    void visit(const Call *op) override {
        if (op->name == func) {
            stream << get_indent() << caller << " uses " << func << "\n";
            last_print_was_ellipsis = false;
        } else {
            IRVisitor::visit(op);
        }
    }

    void visit(const Variable *op) override {
        if (op->type.is_handle() &&
            starts_with(op->name, func + ".") &&
            ends_with(op->name, ".buffer")) {
            stream << get_indent() << caller << " uses " << func << "\n";
            last_print_was_ellipsis = false;
        } else {
            IRVisitor::visit(op);
        }
    }

public:
    PrintUsesOfFunc(string f, std::ostream &s)
        : func(std::move(f)), stream(s) {
    }
};

// A window slides forwards one value at a time, so the loops a dimension of a
// consumer is split into must count through its values in order: serial,
// adjacent, outer outside inner, with constant split factors, and with no tail
// that skips or repeats values anywhere but the outermost of them. Returns
// those loops, outermost first, each paired with the var the dimension was
// split into that spans exactly the loops up to and including it, if any.
// Returns nothing if the stage doesn't have the dimension.
vector<pair<string, string>> validate_slide_level(const Function &f, const LoopLevel &l,
                                                  const Function &g,
                                                  const StageSchedule &s) {
    const string &v = l.var_name();
    auto matches = [&](const string &n) {
        return n == v || ends_with(n, "." + v);
    };
    const string error_prefix = "Func " + f.name() + " was told to slide over " +
                                l.to_string() + ", but ";

    map<string, Expr> alignment = known_extent_alignments(g.schedule(), s);
    // The vars the dimension is currently split into, outermost first, and
    // the var it was split into on the way that spans exactly the ones up to
    // and including each, if any. Only vars split off the outermost do.
    vector<string> digits, spanning;
    for (const Split &split : s.splits()) {
        if (digits.empty() && matches(split.old_var)) {
            digits.push_back(split.old_var);
            spanning.push_back(split.old_var);
        }
        apply_split(split, "", alignment);
        auto k = std::find(digits.begin(), digits.end(), split.old_var);
        switch (split.split_type) {
        case Split::SplitVar:
            if (k != digits.end()) {
                user_assert(is_const(split.factor))
                    << error_prefix << split.old_var << " is split by "
                    << split.factor << ", which is not a constant. The window "
                    << "must advance by a constant amount per iteration of the "
                    << "loop it slides along.\n";
                bool exact = is_const_one(split.factor) || alignment.count(split.outer);
                user_assert(exact ||
                            (k == digits.begin() &&
                             split.tail != TailStrategy::ShiftInwards &&
                             split.tail != TailStrategy::ShiftInwardsAndBlend))
                    << error_prefix << "the split of " << split.old_var
                    << " with TailStrategy::" << split.tail << " means it does not "
                    << "step through its values one at a time. Only the outermost "
                    << "split of the dimension may have a tail, and it can't shift "
                    << "inwards. Use TailStrategy::RoundUp or GuardWithIf, or "
                    << "align_bounds.\n";
                spanning.insert(spanning.begin() + (k - digits.begin()),
                                k == digits.begin() ? split.outer : "");
                *k = split.inner;
                digits.insert(k, split.outer);
            }
            break;
        case Split::RenameVar:
            if (k != digits.end()) {
                if (k == digits.begin()) {
                    spanning[0] = split.outer;
                }
                *k = split.outer;
            }
            break;
        case Split::FuseVars:
            user_assert(std::find(digits.begin(), digits.end(), split.outer) == digits.end() &&
                        std::find(digits.begin(), digits.end(), split.inner) == digits.end())
                << error_prefix << "it is fused into " << split.old_var
                << ". A window can't slide over a fused dimension.\n";
            break;
        }
    }

    // Dims are innermost first.
    vector<Dim> loops(s.dims().rbegin(), s.dims().rend());
    if (digits.empty()) {
        for (const Dim &d : loops) {
            if (matches(d.var)) {
                digits.push_back(d.var);
                spanning.push_back(d.var);
                break;
            }
        }
        if (digits.empty()) {
            return {};
        }
    }
    size_t pos = 0;
    while (loops[pos].var != digits[0]) {
        pos++;
    }
    for (size_t i = 0; i < digits.size(); i++) {
        const Dim *d = pos + i < loops.size() ? &loops[pos + i] : nullptr;
        user_assert(d && d->var == digits[i] &&
                    (d->for_type == ForType::Serial || d->for_type == ForType::Unrolled))
            << error_prefix << "the loop " << (d ? d->var : digits[i])
            << " breaks the sequence. A window can only slide along loops that "
            << "run in order, one iteration at a time, so the loops the "
            << "dimension is split into must be serial and adjacent, outer "
            << "outside inner.\n";
    }

    vector<pair<string, string>> result;
    result.reserve(digits.size());
    for (size_t i = 0; i < digits.size(); i++) {
        result.emplace_back(digits[i], spanning[i]);
    }
    return result;
}

struct SlideLoops {
    LoopLevel level;
    // The loops it slides along, outermost first.
    vector<LoopLevel> loops;
    // As returned by validate_slide_level.
    vector<pair<string, string>> vars;
};

// Returns the loops each slide level slides along, for every stage of the
// consumer that has the dimension.
vector<SlideLoops> validate_slide_levels(const Function &f,
                                         const map<string, Function> &env) {
    vector<SlideLoops> result;
    for (const LoopLevel &l : f.schedule().slide_levels()) {
        auto it = env.find(l.func());
        if (it == env.end()) {
            continue;
        }
        const Function &g = it->second;
        vector<Definition> defs = g.updates();
        if (g.has_pure_definition()) {
            defs.push_back(g.definition());
        }
        for (size_t i = 0; i < defs.size(); i++) {
            for (const Specialization &spec : defs[i].specializations()) {
                defs.push_back(spec.definition);
            }
            vector<pair<string, string>> vars =
                validate_slide_level(f, l, g, defs[i].schedule());
            if (!vars.empty()) {
                SlideLoops s{l, {}, vars};
                for (const auto &[d, var] : vars) {
                    s.loops.emplace_back(g, Var(d));
                    s.loops.back().lock();
                }
                result.push_back(std::move(s));
            }
        }
    }
    return result;
}

// Check a schedule is legal, throwing an error if it is not. Returns whether or
// not a realization of the Func should be injected. Unused intermediate Funcs
// that somehow made it into the Func DAG can be discarded. May also return a
// loop level one-further-in than the current compute_at if there is one. This
// is used by the profiler to give a hint that a Func could be more aggressively
// fused.
bool validate_schedule(Function f, const Stmt &s, const Target &target, bool is_output, LoopLevel &inwards_level, const map<string, Function> &env) {

    // If f is extern, check that none of its inputs are scheduled inline.
    if (f.has_extern_definition()) {
        for (const ExternFuncArgument &arg : f.extern_arguments()) {
            if (arg.is_func()) {
                Function g(arg.func);
                if (!g.is_wrapper() &&
                    g.schedule().compute_level().is_inlined()) {
                    user_error
                        << "Func " << g.name() << " cannot be scheduled to be computed inline, "
                        << "because it is used in the externally-computed function " << f.name() << "\n";
                }
            }
        }

        // Check that extern stages do not have any non-extern loops
        // inside any extern loops, and all loop types are supported
        // for extern stages.
        const vector<Dim> &dims = f.definition().schedule().dims();
        bool is_extern = !dims.empty() ? dims.front().for_type == ForType::Extern : false;
        for (const Dim &i : dims) {
            switch (i.for_type) {
            case ForType::Extern:
                if (!is_extern) {
                    user_error
                        << "Externally defined Func " << f.name()
                        << " cannot have extern loop " << i.var
                        << " outside a non-extern loop.\n";
                }
                break;
            case ForType::Serial:
            case ForType::Parallel:
            case ForType::Unrolled:
                is_extern = false;
                break;
            default:
                user_error
                    << "Externally defined Func " << f.name()
                    << " cannot have loop type " << i.for_type << " (" << i.var << ")\n";
            }
        }
    }

    // Emit a warning if only some of the steps have been scheduled.
    bool any_scheduled = f.has_pure_definition() && f.definition().schedule().touched();
    for (const Definition &r : f.updates()) {
        any_scheduled = any_scheduled || r.schedule().touched();
    }
    if (any_scheduled) {
        for (size_t i = 0; i < f.updates().size(); i++) {
            const Definition &r = f.update((int)i);
            if (!r.schedule().touched()) {
                user_warning
                    << "Update definition " << i
                    << " of function " << f.name()
                    << " has not been scheduled, even though some other"
                    << " definitions have been. You may have forgotten to"
                    << " schedule it. If this was intentional, call "
                    << f.name() << ".update(" << i << ").unscheduled() to suppress"
                    << " this warning.\n";
            }
        }
    }

    // If the func is scheduled to use device API,
    // check that the relevant feature is enabled in the target.
    vector<Definition> definitions;
    if (f.has_pure_definition()) {
        definitions.push_back(f.definition());
    }
    for (const Definition &def : f.updates()) {
        definitions.push_back(def);
    }

    for (size_t i = 0; i < definitions.size(); i++) {
        for (const Specialization &s : definitions[i].specializations()) {
            definitions.push_back(s.definition);
        }
    }

    if (f.has_extern_definition()) {
        const auto api = f.extern_function_device_api();
        if (!target.supports_device_api(api)) {
            user_error << "Func " << f.name() << " has an extern definition that "
                       << "may leave the output with a dirty " << api << " device allocation,"
                       << " but no compatible target feature is enabled in target "
                       << target.to_string() << ", so the pipeline would not be able to "
                       << "copy back the result.";
        }
    }

    int racy_shift_inwards_count = 0;
    int allow_race_conditions_count = 0;
    for (const Definition &def : definitions) {
        const StageSchedule &s = def.schedule();
        set<string> parallel_vars;
        for (const Dim &d : s.dims()) {
            // We don't care about GPU parallelism here
            if (d.for_type == ForType::Parallel) {
                parallel_vars.insert(d.var);
            }
            if (!target.supports_device_api(d.device_api)) {
                user_error << "Schedule for Func " << f.name()
                           << " requires " << d.device_api
                           << " but no compatible target feature is enabled in target "
                           << target.to_string() << "\n";
            }
        }
        if (s.allow_race_conditions()) {
            allow_race_conditions_count++;
        }

        // For purposes of race-detection-warning, any split that
        // is the child of a parallel var is also 'parallel'.
        //
        // However, there are four types of Split, and the concept of a child var varies across them:
        // - For a vanilla split, inner and outer are the children and old_var is the parent.
        // - For rename, the outer is the child and the inner is meaningless.
        // - For fuse, old_var is the child and inner/outer are the parents.
        //
        // (@abadams comments: "I acknowledge that this is gross and should be refactored.")

        // (Note that the splits are ordered, so a single reverse-pass catches all these cases.)
        for (const auto &split : reverse_view(s.splits())) {
            switch (split.split_type) {
            case Split::SplitVar:
                if (parallel_vars.count(split.outer) || parallel_vars.count(split.inner)) {
                    parallel_vars.insert(split.old_var);
                }
                break;
            case Split::FuseVars:
                if (parallel_vars.count(split.old_var)) {
                    parallel_vars.insert(split.inner);
                    parallel_vars.insert(split.outer);
                }
                break;
            case Split::RenameVar:
                if (parallel_vars.count(split.outer)) {
                    parallel_vars.insert(split.old_var);
                }
                break;
            }
        }

        for (const auto &split : s.splits()) {
            // ShiftInwards used inside a parallel split can produce racy (though benignly so) code
            // that TSAN will complain about; issue a warning so that the user doesn't assume
            // the warning is legitimate.
            if (split.tail == TailStrategy::ShiftInwards && parallel_vars.count(split.outer)) {
                racy_shift_inwards_count++;
            }
        }
    }

    if (target.has_feature(Target::TSAN)) {
        if (allow_race_conditions_count > 0) {
            user_warning
                << "Schedule for Func '" << f.name()
                << "'' has one or more uses of allow_race_conditions() in its schedule;\n"
                << "this may report benign data races when run with ThreadSanitizer.\n\n";
        }
        if (racy_shift_inwards_count > 0) {
            user_warning
                << "Schedule for Func '" << f.name()
                << "'' has " << racy_shift_inwards_count << " split(s) using TailStrategy::ShiftInwards inside a parallel loop;\n"
                << "this may report benign data races when run with ThreadSanitizer.\n"
                << "(Note that ShiftInwards splits may be implicitly created by\n"
                << "other scheduling operations, e.g. parallel() and vectorize()).\n\n";
        }
    }

    vector<SlideLoops> slide_loops = validate_slide_levels(f, env);

    if (is_output) {
        // None of the checks below apply to outputs
        return true;
    }

    LoopLevel store_at = f.schedule().store_level();
    LoopLevel compute_at = f.schedule().compute_level();
    LoopLevel hoist_storage_at = f.schedule().hoist_storage_level();

    // Otherwise inspect the uses to see what's ok.
    ComputeLegalSchedules legal(f, env);
    s.accept(&legal);

    if (!is_output && !legal.found) {
        // It's not an output, and it's not called anywhere. Skip it.
        return false;
    }

    if (compute_at.is_inlined()) {
        if (store_at.is_root()) {
            user_error << "Func \"" << f.name() << "\" is scheduled store_root(), but is inlined. Funcs that use store_root must also call compute_root or compute_at.\n";
        } else if (!store_at.is_inlined()) {
            user_error << "Func \"" << f.name() << "\" is scheduled store_at(), but is inlined. Funcs that use store_at must also call compute_at.\n";
        }

        if (hoist_storage_at.is_root()) {
            user_error << "Func \"" << f.name() << "\" is scheduled hoist_storage_root(), but is inlined. Funcs that use hoist_storage_root must also call compute_root or compute_at.\n";
        } else if (!hoist_storage_at.is_inlined()) {
            user_error << "Func \"" << f.name() << "\" is scheduled hoist_storage(), but is inlined. Funcs that use hoist_storage_root must also call compute_at.\n";
        }
    }
    // Check if the schedule of the inlined function is legal. Since only
    // pure function can be inlined, we only need to call the validator on
    // pure function. An inlined Halide Func with multiple stages technically
    // will get lowered into compute_at innermost and thus can be treated
    // similarly as a non-inlined Func.
    if (store_at.is_inlined() && compute_at.is_inlined() && hoist_storage_at.is_inlined()) {
        if (f.is_pure()) {
            validate_schedule_inlined_function(f);
        }
        return true;
    }

    if (f.schedule().ring_buffer().defined() && store_at == hoist_storage_at) {
        user_error << "Func \"" << f.name() << "\" is scheduled with ring_buffer(), but has matching store_at and hoist_storage levels. Add an explicit hoist_storage directive to the schedule to fix the issue.\n";
    }

    // Check if hoist_storage is used with an extern stage
    if (f.has_extern_definition() && !hoist_storage_at.is_inlined() && hoist_storage_at != store_at) {
        user_error << "Func \"" << f.name() << "\" is an extern function with storage hoisted to a different level than store_at. "
                   << "Func::hoist_storage is not currently supported for extern functions.";
    }

    vector<ComputeLegalSchedules::Site> &sites = legal.sites_allowed;
    int store_idx = -1, compute_idx = -1, hoist_storage_idx = -1;
    for (size_t i = 0; i < sites.size(); i++) {
        if (sites[i].loop_level.match(hoist_storage_at)) {
            hoist_storage_idx = i;
        }
        if (sites[i].loop_level.match(store_at) && hoist_storage_idx >= 0) {
            store_idx = i;
        }
        if (sites[i].loop_level.match(compute_at) && store_idx >= 0 && hoist_storage_idx >= 0) {
            compute_idx = i;
        }
    }

    if (target.has_feature(Target::Profile) && compute_idx >= 0) {
        int inwards = compute_idx + 1;
        // Don't count Var::outermost() as further in.
        if (inwards < (int)sites.size() &&
            sites[inwards].loop_level.var().name() == Var::outermost().name()) {
            inwards++;
        }
        if (inwards < (int)sites.size()) {
            inwards_level.set(sites[inwards].loop_level);
            // Lock it now so the injector can inspect it. Levels left unset
            // stay unlocked, and the injector skips them via locked().
            inwards_level.lock();
        }
    }

    std::ostringstream err;

    const auto all_ok = [&]() {
        return store_idx >= 0 && compute_idx >= 0 && hoist_storage_idx >= 0;
    };

    // Check there isn't a parallel loop between the compute_at and the store_at
    if (all_ok()) {
        for (int i = store_idx + 1; i <= compute_idx; i++) {
            if (sites[i].is_parallel) {
                err << "Func \"" << f.name()
                    << "\" is stored outside the parallel/vectorized/gpu_block loop over "
                    << sites[i].loop_level.to_string()
                    << " but computed within it. This is a potential race condition.\n";
                store_idx = compute_idx = hoist_storage_idx = -1;
            }
        }
    }

    // Check there isn't a parallel loop between the compute_at and the hoist_storage_at
    if (all_ok()) {
        for (int i = hoist_storage_idx + 1; i <= compute_idx; i++) {
            if (sites[i].is_parallel) {
                err << "Func \"" << f.name()
                    << "\" storage is hoisted outside the parallel/vectorized/gpu_block loop over "
                    << sites[i].loop_level.to_string()
                    << " but computed within it. This is a potential race condition.\n";
                store_idx = compute_idx = hoist_storage_idx = -1;
            }
        }
    }

    if (!all_ok()) {
        err << "Func \"" << f.name() << "\" is computed at the following invalid location:\n"
            << "  " << schedule_to_source(f, store_at, compute_at) << "\n"
            << "Legal locations for this function are:\n";
        for (const auto &site : sites) {
            err << "  " << schedule_to_source(f, site.loop_level, site.loop_level) << "\n";
        }
        err << "\"" << f.name() << "\" is used in the following places:\n";
        PrintUsesOfFunc printer(f.name(), err);
        s.accept(&printer);

        user_error << err.str();
    }

    // The window lives in f's storage and moves as f is computed, so every
    // loop it slides along must be between the two. A stage of the consumer
    // with none of those loops around f's uses doesn't move the window.
    for (const SlideLoops &s : slide_loops) {
        bool around_uses = false;
        for (const LoopLevel &loop : s.loops) {
            for (const auto &site : sites) {
                around_uses |= site.loop_level.match(loop);
            }
        }
        if (!around_uses) {
            continue;
        }
        for (size_t k = 0; k < s.loops.size(); k++) {
            const LoopLevel &loop = s.loops[k];
            bool encloses = false;
            for (size_t i = 0; i < sites.size(); i++) {
                if (!sites[i].loop_level.match(loop)) {
                    continue;
                }
                user_assert((int)i > store_idx)
                    << "Func " << f.name() << " was told to slide over " << s.level.to_string()
                    << ", but that dimension varies over the loop " << loop.to_string()
                    << ", which is outside " << f.name() << "'s storage. Sliding "
                    << "would read values from a previous iteration of that loop, "
                    << "which have been thrown away by then. Store " << f.name()
                    << " at a coarser level, or slide over a dimension that doesn't "
                    << "span that loop.\n";
                encloses |= (int)i <= compute_idx;
            }
            if (encloses) {
                continue;
            }
            user_assert(k > 0)
                << "Func " << f.name() << " was told to slide over " << s.level.to_string()
                << ", but it is computed outside the loop " << loop.to_string()
                << ", so the window would never move. Compute " << f.name()
                << " at or inside that loop.\n";
            // Suggest the var split into exactly the loops around f, if any.
            const string &outer = s.vars[k - 1].second;
            auto user_name = [&](const string &var) {
                return s.level.func() + "." + var.substr(var.rfind('.') + 1);
            };
            std::ostringstream suggestion;
            if (!outer.empty()) {
                suggestion << "Slide over " << user_name(outer) << " instead, which "
                           << "is the part of " << s.level.to_string() << " outside "
                           << f.name() << "'s compute level, or compute " << f.name();
            } else {
                suggestion << "Compute " << f.name();
            }
            user_error
                << "Func " << f.name() << " was told to slide over " << s.level.to_string()
                << ", but it is computed outside the loop " << user_name(s.vars[k].first)
                << ", which that dimension also varies over. " << suggestion.str() << " at or inside "
                << user_name(s.vars.back().first) << ".\n";
        }
    }

    return true;
}

void validate_output_schedules(const vector<Function> &outputs) {
    for (Function f : outputs) {
        FuncSchedule &sched = f.schedule();

        auto reject_storage_directive = [&](const char *directive, const string &var = {}) {
            user_error << directive << (var.empty() ? "" : " on dimension " + var)
                       << " is only supported for internal allocations, but "
                       << f.name() << " is a pipeline output. Use output_buffer() or "
                       << "output_buffers() to constrain a caller-provided buffer.\n";
        };
        if (!sched.storage_splits().empty()) {
            reject_storage_directive("split_storage");
        }
        if (sched.storage_order_explicit()) {
            reject_storage_directive("reorder_storage");
        }
        if (sched.memory_type() != MemoryType::Auto) {
            reject_storage_directive("store_in");
        }
        if (sched.ring_buffer().defined()) {
            reject_storage_directive("ring_buffer");
        }
        const auto &dims = sched.storage_dims();
        internal_assert(dims.size() == f.args().size());
        for (size_t i = 0; i < dims.size(); ++i) {
            const StorageDim &dim = dims[i];
            // Older serialized schedules only record the final storage order.
            if (dim.var != f.args()[i]) {
                reject_storage_directive("reorder_storage");
            }
            if (dim.alignment.defined()) {
                reject_storage_directive("align_storage", dim.var);
            }
            if (dim.bound.defined()) {
                reject_storage_directive("bound_storage", dim.var);
            }
            if (dim.fold_factor.defined()) {
                reject_storage_directive("fold_storage", dim.var);
            }
        }

        // Treat unscheduled as root
        for (LoopLevel *l : {&sched.compute_level(), &sched.store_level(), &sched.hoist_storage_level()}) {
            if (l->is_inlined()) {
                *l = LoopLevel::root();
                l->lock();
            } else if (!l->is_root()) {
                user_error
                    << "Func " << f.name() << " is an output, so must be scheduled"
                    << " compute_root, store_root, and hoist_storage_root (which is the"
                    << " default). The requested compute, store, and hoist_storage levels are "
                    << sched.compute_level() << ", "
                    << sched.store_level() << ", and "
                    << sched.hoist_storage_level() << " respectively.\n";
            }
        }
    }
}

string find_output_buffer_constraint(const Parameter &buffer) {
    if (buffer.host_alignment() != buffer.type().bytes()) {
        return "host alignment";
    }
    if (buffer.memory_type() != MemoryType::Auto) {
        return "memory type";
    }

    // Estimates are valid for intermediate Funcs and are also stored here.
    const auto &dims = buffer.buffer_constraints();
    for (size_t i = 0; i < dims.size(); ++i) {
        const BufferConstraint &dim = dims[i];
        if (dim.min.defined()) {
            return concat_strings("min of dimension ", i);
        }
        if (dim.extent.defined()) {
            return concat_strings("extent of dimension ", i);
        }
        // Older serialized pipelines don't record whether a stride was explicit.
        // The only implicit stride constraint is unit stride in dimension zero.
        if (dim.stride.defined() && (dim.stride_is_explicit || i != 0 || !is_const_one(dim.stride))) {
            return concat_strings("stride of dimension ", i);
        }
    }
    return {};
}

void validate_output_buffer_constraints(const vector<Function> &outputs, const map<string, Function> &env) {
    // In older serialized pipelines, a clone can share its original's buffer
    // Parameters. If a Parameter describes an actual output, its constraints apply.
    set<Parameter> output_buffers;
    for (const Function &f : outputs) {
        const auto &buffers = f.output_buffers();
        output_buffers.insert(buffers.begin(), buffers.end());
    }
    for (const auto &[name, f] : env) {
        for (const Parameter &buffer : f.output_buffers()) {
            if (!output_buffers.count(buffer)) {
                const string constraint = find_output_buffer_constraint(buffer);
                user_assert(constraint.empty())
                    << "Cannot constrain the " << constraint << " of output buffer \"" << buffer.name()
                    << "\" because Func \"" << name << "\" is not a pipeline output.\n";
            }
        }
    }
}

void validate_fused_group_schedule_helper(const string &fn,
                                          size_t stage_index,
                                          const Definition &def_1,
                                          const map<string, Function> &env) {
    internal_assert(def_1.defined());
    for (const auto &p : def_1.schedule().fused_pairs()) {
        internal_assert((fn == p.func_1) && (stage_index == p.stage_1));

        const auto &iter1 = env.find(p.func_1);
        const auto &iter2 = env.find(p.func_2);
        internal_assert((iter1 != env.end()) && (iter2 != env.end()));

        const Function &func_1 = iter1->second;
        const Function &func_2 = iter2->second;
        const Definition &def_2 = (p.stage_2 == 0) ? func_2.definition() : func_2.update((int)(p.stage_2 - 1));
        internal_assert(def_2.defined());

        // f2.compute_with(f1, var) is allowed only if f2 has no specializations.
        user_assert(func_2.definition().specializations().empty())
            << "Func " << func_2.name() << " is scheduled to be computed with "
            << func_1.name() << ", so it must not have any specializations.\n";

        // Verify that the functions being computed with are not scheduled inline.
        user_assert(!func_1.schedule().compute_level().is_inlined())
            << "Invalid compute_with: " << p.func_1 << ".s" << p.stage_1
            << " is scheduled inline.\n";
        user_assert(!func_2.schedule().compute_level().is_inlined())
            << "Invalid compute_with: " << p.func_2 << ".s" << p.stage_2
            << " is scheduled inline.\n";

        // Verify that the functions being computed with does not have extern definitions.
        user_assert(!func_1.has_extern_definition())
            << "Invalid compute_with: " << p.func_1 << ".s" << p.stage_1
            << " has extern definition.\n";
        user_assert(!func_2.has_extern_definition())
            << "Invalid compute_with: " << p.func_2 << ".s" << p.stage_2
            << " has extern definition.\n";

        // Verify that they are computed at the same loop level.
        user_assert(func_1.schedule().compute_level() == func_2.schedule().compute_level())
            << "Invalid compute_with: the compute levels of " << p.func_1 << ".s" << p.stage_1
            << " (computed at " << func_1.schedule().compute_level().to_string()
            << ") and " << p.func_2 << ".s" << p.stage_2 << " ("
            << func_2.schedule().compute_level().to_string() << ") do not match.\n";

        const vector<Dim> &dims_1 = def_1.schedule().dims();
        const vector<Dim> &dims_2 = def_2.schedule().dims();

        // Assert that the variable specified in compute_with is in the dim list.
        const auto &iter_1 =
            std::find_if(dims_1.begin(), dims_1.end(),
                         [&p](const Dim &d) {
                             return var_name_match(d.var, p.var_name);
                         });
        user_assert(iter_1 != dims_1.end())
            << "Invalid compute_with: cannot find " << p.var_name << " in "
            << p.func_1 << ".s" << p.stage_1 << "\n";

        const auto &iter_2 =
            std::find_if(dims_2.begin(), dims_2.end(),
                         [&p](const Dim &d) {
                             return var_name_match(d.var, p.var_name);
                         });
        user_assert(iter_2 != dims_2.end())
            << "Invalid compute_with: cannot find " << p.var_name << " in "
            << p.func_2 << ".s" << p.stage_2 << "\n";

        // Verify that their dimensions up to "var_name" are the same.
        size_t start_fuse_1 = (size_t)(iter_1 - dims_1.begin());
        size_t start_fuse_2 = (size_t)(iter_2 - dims_2.begin());

        int n_fused = (int)(dims_1.size() - start_fuse_1 - 1);  // Ignore __outermost
        user_assert(n_fused == (int)(dims_2.size() - start_fuse_2 - 1))
            << "Invalid compute_with: # of fused dims of " << p.func_1 << ".s"
            << p.stage_1 << " and " << p.func_2 << ".s" << p.stage_2 << " do not match.\n";

        for (int i = 0; i < n_fused; ++i) {
            const Dim &d1 = dims_1[start_fuse_1 + i];
            const Dim &d2 = dims_2[start_fuse_2 + i];
            user_assert(var_name_match(d1.var, d2.var)) << "Invalid compute_with: names of dim "
                                                        << i << " of " << p.func_1 << ".s"
                                                        << p.stage_1 << "(" << d1.var << ") and " << p.func_2
                                                        << ".s" << p.stage_2 << "(" << d2.var << ") do not match.\n";
            user_assert(d1.for_type == d2.for_type) << "Invalid compute_with: for types of dim "
                                                    << i << " of " << p.func_1 << ".s" << p.stage_1 << "("
                                                    << d1.var << " is " << d1.for_type << ") and " << p.func_2
                                                    << ".s" << p.stage_2 << "(" << d2.var << " is " << d2.for_type
                                                    << ") do not match.\n";
            user_assert(d1.device_api == d2.device_api) << "Invalid compute_with: device APIs of dim "
                                                        << i << " of " << p.func_1 << ".s" << p.stage_1 << "("
                                                        << d1.var << " is " << d1.device_api << ") and " << p.func_2
                                                        << ".s" << p.stage_2 << "(" << d2.var << " is " << d2.device_api
                                                        << ") do not match.\n";
            user_assert(d1.dim_type == d2.dim_type) << "Invalid compute_with: types of dim "
                                                    << i << " of " << p.func_1 << ".s" << p.stage_1 << "("
                                                    << d1.var << " is " << d1.dim_type << ") and " << p.func_2
                                                    << ".s" << p.stage_2 << "(" << d2.var << " is " << d2.dim_type
                                                    << ") do not match.\n";
        }
    }
}

void validate_fused_groups_schedule(const vector<vector<string>> &fused_groups, const map<string, Function> &env) {
    for (const vector<string> &group : fused_groups) {
        for (const auto &fn : group) {
            const auto &iter = env.find(fn);
            internal_assert(iter != env.end());
            if (iter->second.has_extern_definition()) {
                continue;
            }

            validate_fused_group_schedule_helper(
                iter->first, 0, iter->second.definition(), env);
            for (const auto &s : iter->second.definition().specializations()) {
                validate_fused_group_schedule_helper(
                    iter->first, 0, s.definition, env);
            }
            for (size_t i = 0; i < iter->second.updates().size(); ++i) {
                const auto &update_stage = iter->second.updates()[i];
                validate_fused_group_schedule_helper(
                    iter->first, i + 1, update_stage, env);
                for (const auto &s : update_stage.specializations()) {
                    validate_fused_group_schedule_helper(
                        iter->first, i + 1, s.definition, env);
                }
            }
        }
    }
}

class RemoveLoopsOverOutermost : public IRMutator {
    using IRMutator::visit;

    Stmt visit(const For *op) override {
        if (ends_with(op->name, ".__outermost") &&
            op->for_type != ForType::Parallel &&
            can_prove(op->min == op->max) &&
            op->device_api == DeviceAPI::None) {
            return mutate(substitute(op->name, op->min, op->body));
        } else {
            return IRMutator::visit(op);
        }
    }

    Stmt visit(const LetStmt *op) override {
        if (ends_with(op->name, ".__outermost.loop_min") ||
            ends_with(op->name, ".__outermost.loop_max")) {
            return mutate(substitute(op->name, simplify(op->value), op->body));
        } else {
            return IRMutator::visit(op);
        }
    }
};

class ValidateHostLoopContext : public IRVisitor {
    using IRVisitor::visit;

    DeviceAPI current_device_api = DeviceAPI::Host;

    void visit(const For *op) override {
        if (op->device_api == DeviceAPI::Host) {
            user_assert(current_device_api == DeviceAPI::Host ||
                        current_device_api == DeviceAPI::SMEStreaming)
                << "The host() schedule directive cannot be used inside a "
                << current_device_api << " loop. It is currently only supported "
                << "to leave an enclosing sme_streaming() loop or in host loop redundantly.\n";
        }

        const DeviceAPI next_device_api =
            op->device_api == DeviceAPI::None ? current_device_api : op->device_api;
        ScopedValue<DeviceAPI> scoped_device_api(current_device_api, next_device_api);
        IRVisitor::visit(op);
    }
};

bool group_should_be_inlined(const vector<Function> &funcs) {
    return (funcs.size() == 1 &&
            (funcs[0].has_extern_definition() || funcs[0].definition().schedule().fused_pairs().empty()) &&
            funcs[0].can_be_inlined() &&
            funcs[0].schedule().compute_level().is_inlined());
}

}  // namespace

Stmt schedule_functions(const vector<Function> &outputs,
                        const vector<vector<string>> &fused_groups,
                        const map<string, Function> &env,
                        const Target &target,
                        bool &any_memoized) {
    string root_var = LoopLevel::root().lock().to_string();
    Stmt s = For::make(root_var, 0, 0, ForType::Serial, Partition::Never, DeviceAPI::Host, Evaluate::make(0));

    any_memoized = false;

    validate_output_schedules(outputs);
    validate_output_buffer_constraints(outputs, env);

    validate_fused_groups_schedule(fused_groups, env);

    // Collect consecutive inlinable groups and apply them in one
    // inline_functions pass. We flush the batch before each realization so
    // the realization's validate_schedule sees the post-inline 's' (its
    // callers, if they were inlined, will have been substituted in by then).
    vector<Function> pending_inlines;
    auto flush_pending_inlines = [&]() {
        if (pending_inlines.empty()) {
            return;
        }
        debug(1) << "Inlining group of " << pending_inlines.size()
                 << " function(s): " << pending_inlines << "\n";
        s = inline_functions(s, pending_inlines);
        pending_inlines.clear();
        debug(2) << "Lowering after inlining group of functions:\n"
                 << s << "\n";
    };

    for (const auto &group : reverse_view(fused_groups)) {
        vector<Function> group_funcs;
        group_funcs.reserve(group.size());
        for (const string &name : group) {
            group_funcs.push_back(env.find(name)->second);
        }

        if (group_should_be_inlined(group_funcs)) {
            // Inlinable groups have a single pure func. Check the
            // schedule-property errors directly here; we can't call
            // validate_schedule (which walks 's' for call sites) because
            // batched inline chains may not yet have their inner call
            // sites exposed in 's'.
            const Function &f = group_funcs[0];
            const LoopLevel &store_at = f.schedule().store_level();
            const LoopLevel &hoist_storage_at = f.schedule().hoist_storage_level();
            if (store_at.is_root()) {
                user_error << "Func \"" << f.name() << "\" is scheduled store_root(), but is inlined. Funcs that use store_root must also call compute_root or compute_at.\n";
            } else if (!store_at.is_inlined()) {
                user_error << "Func \"" << f.name() << "\" is scheduled store_at(), but is inlined. Funcs that use store_at must also call compute_at.\n";
            }
            if (hoist_storage_at.is_root()) {
                user_error << "Func \"" << f.name() << "\" is scheduled hoist_storage_root(), but is inlined. Funcs that use hoist_storage_root must also call compute_root or compute_at.\n";
            } else if (!hoist_storage_at.is_inlined()) {
                user_error << "Func \"" << f.name() << "\" is scheduled hoist_storage(), but is inlined. Funcs that use hoist_storage_root must also call compute_at.\n";
            }
            validate_schedule_inlined_function(f);
            pending_inlines.push_back(f);
            continue;
        }

        // Realization: flush any pending inlines first so that
        // validate_schedule and the InjectFunctionRealization walk see the
        // post-inline 's'. In particular, ComputeLegalSchedules inside
        // validate_schedule needs the inlined call sites to be visible to
        // find this group's funcs.
        flush_pending_inlines();

        vector<Function> funcs;
        vector<bool> is_output_list;
        // Parallel to funcs: the loop level one further in than each Func's
        // compute_at, if any, for the profiler's could-compute-inwards hint.
        std::vector<LoopLevel> inwards;
        for (const Function &f : group_funcs) {
            bool is_output = false;
            for (const Function &o : outputs) {
                is_output = is_output | o.same_as(f);
            }

            // The way in which the function was referred to in the
            // function DAG might not actually result in a use in the
            // code. This can happen if you inline a Tuple function,
            // ignoring one of the Tuple elements, and that Tuple
            // element is the sole call to a function with an update
            // definition.
            // validate_schedule locks inwards_level if it sets one; otherwise
            // it stays unlocked/undefined and the injector skips it.
            LoopLevel inwards_level;
            if (validate_schedule(f, s, target, is_output, inwards_level, env)) {
                any_memoized = any_memoized || f.schedule().memoized();
                funcs.push_back(f);
                is_output_list.push_back(is_output);
                inwards.push_back(inwards_level);
            }
        }

        if (funcs.empty()) {
            continue;
        }

        if (group_should_be_inlined(funcs)) {
            debug(1) << "Inlining " << funcs[0].name() << "\n";
            s = inline_function(s, funcs[0]);
        } else {
            debug(1) << "Injecting realization of " << funcs << "\n";
            InjectFunctionRealization injector(funcs, is_output_list, inwards, target, env);
            s = injector(s);
            internal_assert(injector.found_store_level() &&
                            injector.found_compute_level() &&
                            injector.found_hoist_storage_level());
        }

        debug(2) << s << "\n";
    }
    flush_pending_inlines();

    // We can remove the loop over root now. It's the outermost one.
    s = mutate_with(s, [&](auto *self, const For *op) {
        return op->body;
    });

    // We can also remove all the loops over __outermost now.
    s = RemoveLoopsOverOutermost()(s);

    ValidateHostLoopContext validate_host_loop_context;
    s.accept(&validate_host_loop_context);

    return s;
}

}  // namespace Internal
}  // namespace Halide
