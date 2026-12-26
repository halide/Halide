#include "StorageFolding.h"

#include "Bounds.h"
#include "CSE.h"
#include "Debug.h"
#include "ExprUsesVar.h"
#include "IRMutator.h"
#include "IROperator.h"
#include "IRPrinter.h"
#include "Monotonic.h"
#include "Simplify.h"
#include "Substitute.h"
#include "Util.h"
#include <algorithm>
#include <utility>

namespace Halide {
namespace Internal {

namespace {

using std::map;
using std::string;
using std::vector;

// Count the most producers of a particular func on any one path through the
// Stmt. The two branches of an if, e.g. two specializations, are separate paths.
class CountProducers : public IRVisitor {
    const std::string &name;

    void visit(const ProducerConsumer *op) override {
        if (op->is_producer && (op->name == name)) {
            count++;
        } else {
            IRVisitor::visit(op);
        }
    }

    void visit(const IfThenElse *op) override {
        int before = count;
        op->then_case.accept(this);
        int then_count = count;
        count = before;
        if (op->else_case.defined()) {
            op->else_case.accept(this);
        }
        count = std::max(count, then_count);
    }

    using IRVisitor::visit;

public:
    int count = 0;

    CountProducers(const std::string &name)
        : name(name) {
    }
};

int count_producers(const Stmt &in, const std::string &name) {
    CountProducers counter(name);
    in.accept(&counter);
    return counter.count;
}

bool storage_arg_was_split(const Function &func, const std::string &arg) {
    const vector<StorageSplit> &splits = func.schedule().storage_splits();
    return std::any_of(splits.begin(), splits.end(),
                       [&](const StorageSplit &split) {
                           return split.old_var == arg;
                       });
}

// The buffer dimension that holds a pure arg of a function. Funcs with storage
// splits have buffers in storage order.
int storage_position(const Function &func, int arg) {
    if (func.schedule().storage_splits().empty()) {
        return arg;
    }
    const vector<StorageDim> &dims = func.schedule().storage_dims();
    for (size_t i = 0; i < dims.size(); i++) {
        if (dims[i].var == func.args()[arg]) {
            return (int)i;
        }
    }
    internal_error << "Arg " << func.args()[arg] << " of " << func.name() << " not found in storage dims\n";
    return -1;
}

// Fold the storage of a function in a particular dimension by a particular factor
class FoldStorageOfFunction : public IRMutator {
    string func;
    int dim;
    Expr factor;
    string dynamic_footprint;

    using IRMutator::visit;

    Expr visit(const Call *op) override {
        Expr expr = IRMutator::visit(op);
        op = expr.as<Call>();
        internal_assert(op);
        if (op->name == func && op->call_type == Call::Halide) {
            vector<Expr> args = op->args;
            internal_assert(dim < (int)args.size());
            args[dim] = is_const_one(factor) ? 0 : (args[dim] % factor);
            expr = op->with(args);
        } else if (op->name == Call::buffer_crop) {
            Expr source = op->args[2];
            const Variable *buf_var = source.as<Variable>();
            if (buf_var &&
                starts_with(buf_var->name, func + ".") &&
                ends_with(buf_var->name, ".buffer")) {
                // We are taking a crop of a folded buffer. For now
                // we'll just assert that the crop doesn't wrap
                // around, so that the crop doesn't need to be treated
                // as a folded buffer too. But to take the crop, we
                // need to use folded coordinates, and then restore
                // the non-folded min after the crop operation.

                // Pull out the expressions we need
                internal_assert(op->args.size() >= 5);
                Expr mins_arg = op->args[3];
                Expr extents_arg = op->args[4];
                const Call *mins_call = mins_arg.as<Call>();
                const Call *extents_call = extents_arg.as<Call>();
                internal_assert(mins_call && extents_call);
                vector<Expr> mins = mins_call->args;
                const vector<Expr> &extents = extents_call->args;
                internal_assert(dim < (int)mins.size() && dim < (int)extents.size());
                Expr old_min = mins[dim];
                Expr old_extent = extents[dim];

                // Rewrite the crop args
                mins[dim] = old_min % factor;
                Expr new_mins = Call::make(type_of<int *>(), Call::make_struct, mins, Call::Intrinsic);
                vector<Expr> new_args = op->args;
                new_args[3] = new_mins;
                expr = Call::make(op->type, op->name, new_args, op->call_type);

                // Inject the assertion
                Expr no_wraparound = mins[dim] + extents[dim] <= factor;

                Expr valid_min = old_min;
                if (!dynamic_footprint.empty()) {
                    // If the footprint is being tracked dynamically, it's
                    // not enough to just check we don't overlap a
                    // fold. We also need to check the min against the
                    // valid min.

                    // TODO: dynamic footprint is no longer the min, and may be tracked separately on producer and consumer sides (head vs tail)
                    valid_min =
                        Load::make(Int(32), dynamic_footprint, 0);
                    Expr check = (old_min >= valid_min &&
                                  (old_min + old_extent - 1) < valid_min + factor);
                    no_wraparound = no_wraparound && check;
                }

                Expr error = Call::make(Int(32), "halide_error_bad_extern_fold",
                                        {Expr(func), Expr(dim), old_min, old_extent, valid_min, factor},
                                        Call::Extern);
                expr = Call::make(op->type, Call::require,
                                  {no_wraparound, expr, error}, Call::Intrinsic);

                // Restore the correct min coordinate
                expr = Call::make(op->type, Call::buffer_set_bounds,
                                  {expr, dim, old_min, old_extent}, Call::Extern);
            }
        }
        return expr;
    }

    Stmt visit(const Provide *op) override {
        Stmt stmt = IRMutator::visit(op);
        op = stmt.as<Provide>();
        internal_assert(op);
        if (op->name == func) {
            vector<Expr> args = op->args;
            args[dim] = is_const_one(factor) ? 0 : (args[dim] % factor);
            stmt = op->with(op->values, args, op->predicate);
        }
        return stmt;
    }

public:
    FoldStorageOfFunction(string f, int d, Expr e, string p)
        : func(std::move(f)), dim(d), factor(std::move(e)), dynamic_footprint(std::move(p)) {
    }
};

// Inject dynamic folding checks against a tracked live range.
class InjectFoldingCheck : public IRMutator {
    Function func;
    string head, tail, loop_var;
    Expr sema_var;
    int dim;
    bool in_produce;
    const StorageDim &storage_dim;
    using IRMutator::visit;

    Stmt visit(const ProducerConsumer *op) override {
        if (op->name == func.name()) {
            Stmt body = op->body;
            if (op->is_producer) {
                if (func.has_extern_definition()) {
                    // We'll update the valid min at the buffer_crop call.
                    in_produce = true;
                    body = mutate(op->body);
                } else {
                    // Update valid range based on bounds written to.
                    Box b = box_provided(body, func.name());
                    Expr old_leading_edge =
                        Load::make(Int(32), head + "_next", 0);

                    internal_assert(!b.empty());

                    // Track the logical address range the memory
                    // currently represents.
                    Expr new_leading_edge;
                    if (storage_dim.fold_forward) {
                        new_leading_edge = max(b[dim].max, old_leading_edge);
                    } else {
                        new_leading_edge = min(b[dim].min, old_leading_edge);
                    }

                    string new_leading_edge_var_name = unique_name('t');
                    Expr new_leading_edge_var = Variable::make(Int(32), new_leading_edge_var_name);

                    Stmt update_leading_edge =
                        Store::make(head, new_leading_edge_var, 0);
                    Stmt update_next_leading_edge =
                        Store::make(head + "_next", new_leading_edge_var, 0);

                    // Check the region being written to in this
                    // iteration lies within the range of coordinates
                    // currently represented.
                    Expr fold_non_monotonic_error =
                        Call::make(Int(32), "halide_error_bad_fold",
                                   {func.name(), storage_dim.var, loop_var},
                                   Call::Extern);

                    Expr in_valid_range;
                    if (storage_dim.fold_forward) {
                        in_valid_range = b[dim].min > new_leading_edge - storage_dim.fold_factor;
                    } else {
                        in_valid_range = b[dim].max < new_leading_edge + storage_dim.fold_factor;
                    }
                    Stmt check_in_valid_range =
                        AssertStmt::make(in_valid_range, fold_non_monotonic_error);

                    Expr extent = b[dim].max - b[dim].min + 1;

                    // Separately check the extent for *this* loop iteration fits.
                    Expr fold_too_small_error =
                        Call::make(Int(32), "halide_error_fold_factor_too_small",
                                   {func.name(), storage_dim.var, storage_dim.fold_factor, loop_var, extent},
                                   Call::Extern);

                    Stmt check_extent =
                        AssertStmt::make(extent <= storage_dim.fold_factor, fold_too_small_error);

                    Stmt checks = Block::make({check_extent, check_in_valid_range,
                                               update_leading_edge, update_next_leading_edge});
                    if (func.schedule().async()) {
                        Expr to_acquire;
                        if (storage_dim.fold_forward) {
                            to_acquire = new_leading_edge_var - old_leading_edge;
                        } else {
                            to_acquire = old_leading_edge - new_leading_edge_var;
                        }
                        body = Block::make(checks, body);
                        body = Acquire::make(sema_var, to_acquire, body);
                        body = LetStmt::make(new_leading_edge_var_name, new_leading_edge, body);
                    } else {
                        checks = LetStmt::make(new_leading_edge_var_name, new_leading_edge, checks);
                        body = Block::make(checks, body);
                    }
                }

            } else {
                // Check the accessed range against the valid range.
                Box b = box_required(body, func.name());
                if (b.empty()) {
                    // Must be used in an extern call (TODO:
                    // assert this, TODO: What if it's used in an
                    // extern call and native Halide). We'll
                    // update the valid min at the buffer_crop
                    // call.
                    in_produce = false;
                    body = mutate(op->body);
                } else {
                    Expr leading_edge =
                        Load::make(Int(32), tail + "_next", 0);

                    if (func.schedule().async()) {
                        Expr new_leading_edge;
                        if (storage_dim.fold_forward) {
                            new_leading_edge = b[dim].min - 1 + storage_dim.fold_factor;
                        } else {
                            new_leading_edge = b[dim].max + 1 - storage_dim.fold_factor;
                        }
                        string new_leading_edge_name = unique_name('t');
                        Expr new_leading_edge_var = Variable::make(Int(32), new_leading_edge_name);
                        Expr to_release;
                        if (storage_dim.fold_forward) {
                            to_release = new_leading_edge_var - leading_edge;
                        } else {
                            to_release = leading_edge - new_leading_edge_var;
                        }
                        Expr release_producer =
                            Call::make(Int(32), "halide_semaphore_release", {sema_var, to_release}, Call::Extern);
                        // The consumer is going to get its own forked copy of the footprint, so it needs to update it too.
                        Stmt update_leading_edge = Store::make(tail, new_leading_edge_var, 0);
                        update_leading_edge = Block::make(Store::make(tail + "_next", new_leading_edge_var, 0),
                                                          update_leading_edge);
                        update_leading_edge = Block::make(Evaluate::make(release_producer), update_leading_edge);
                        update_leading_edge = LetStmt::make(new_leading_edge_name, new_leading_edge, update_leading_edge);
                        body = Block::make(update_leading_edge, body);
                    } else {
                        Expr check;
                        if (storage_dim.fold_forward) {
                            check = (b[dim].min > leading_edge - storage_dim.fold_factor && b[dim].max <= leading_edge);
                        } else {
                            check = (b[dim].max < leading_edge + storage_dim.fold_factor && b[dim].min >= leading_edge);
                        }
                        Expr bad_fold_error = Call::make(Int(32), "halide_error_bad_fold",
                                                         {func.name(), storage_dim.var, loop_var},
                                                         Call::Extern);
                        body = Block::make(AssertStmt::make(check, bad_fold_error), body);
                    }
                }
            }

            return op->with(body);
        } else {
            return IRMutator::visit(op);
        }
    }

    Stmt visit(const LetStmt *op) override {
        if (starts_with(op->name, func.name() + ".") &&
            ends_with(op->name, ".tmp_buffer")) {

            Stmt body = op->body;
            Expr buf = Variable::make(type_of<halide_buffer_t *>(), op->name);

            if (in_produce) {
                // We're taking a crop of the buffer to act as an output
                // to an extern stage. Update the valid min or max
                // coordinate accordingly.

                Expr leading_edge;
                if (storage_dim.fold_forward) {
                    leading_edge =
                        Call::make(Int(32), Call::buffer_get_max, {buf, dim}, Call::Extern);
                } else {
                    leading_edge =
                        Call::make(Int(32), Call::buffer_get_min, {buf, dim}, Call::Extern);
                }

                Stmt update_leading_edge =
                    Store::make(head, leading_edge, 0);
                body = Block::make(update_leading_edge, body);

                // We don't need to make sure the min is moving
                // monotonically, because we can't do sliding window on
                // extern stages, so we don't have to worry about whether
                // we're preserving valid values from previous loop
                // iterations.

                if (func.schedule().async()) {
                    Expr old_leading_edge =
                        Load::make(Int(32), head, 0);
                    Expr to_acquire;
                    if (storage_dim.fold_forward) {
                        to_acquire = leading_edge - old_leading_edge;
                    } else {
                        to_acquire = old_leading_edge - leading_edge;
                    }
                    body = Acquire::make(sema_var, to_acquire, body);
                }
            } else {
                // We're taking a crop of the buffer to act as an input
                // to an extern stage. Update the valid min or max
                // coordinate accordingly.

                Expr leading_edge;
                if (storage_dim.fold_forward) {
                    leading_edge =
                        Call::make(Int(32), Call::buffer_get_min, {buf, dim}, Call::Extern) - 1 + storage_dim.fold_factor;
                } else {
                    leading_edge =
                        Call::make(Int(32), Call::buffer_get_max, {buf, dim}, Call::Extern) + 1 - storage_dim.fold_factor;
                }

                Stmt update_leading_edge =
                    Store::make(tail, leading_edge, 0);
                body = Block::make(update_leading_edge, body);

                if (func.schedule().async()) {
                    Expr old_leading_edge =
                        Load::make(Int(32), tail, 0);
                    Expr to_release;
                    if (storage_dim.fold_forward) {
                        to_release = leading_edge - old_leading_edge;
                    } else {
                        to_release = old_leading_edge - leading_edge;
                    }
                    Expr release_producer =
                        Call::make(Int(32), "halide_semaphore_release", {sema_var, to_release}, Call::Extern);
                    body = Block::make(Evaluate::make(release_producer), body);
                }
            }

            return op->with(op->value, body);
        } else {
            return op->with(op->value, mutate(op->body));
        }
    }

public:
    InjectFoldingCheck(Function func,
                       string head, string tail,
                       string loop_var, Expr sema_var,
                       int dim, const StorageDim &storage_dim)
        : func(std::move(func)),
          head(std::move(head)), tail(std::move(tail)), loop_var(std::move(loop_var)), sema_var(std::move(sema_var)),
          dim(dim), storage_dim(storage_dim) {
    }
};

struct Semaphore {
    string name;
    Expr var;
    Expr init;
};

class HasExternConsumer : public IRVisitor {

    using IRVisitor::visit;

    void visit(const Variable *op) override {
        if (op->name == func + ".buffer") {
            result = true;
        }
    }

    const std::string &func;

public:
    HasExternConsumer(const std::string &func)
        : func(func) {
    }
    bool result = false;
};

// Finds the widest vectorized loop that the coordinate of an access to a Func
// along a candidate fold dimension depends on, directly or through lets. Such
// an access spans that many consecutive coordinates, which can wrap around the
// fold and turn a dense vector access into a gather or scatter. Ordinary
// allocations therefore aren't folded along that dimension unless the
// schedule asks for it. Allocations in registers are still folded, with the
// factor rounded up to a multiple of the width, so that register rotation can
// move whole vectors.
class VectorAccessOfFoldedDim : public IRVisitor {
    using IRVisitor::visit;

    int lanes_of(const Expr &e) const {
        int l = 0;
        visit_with(e, [&](auto *, const Variable *op) {
            if (const int *v = vector_lanes.find(op->name)) {
                l = std::max(l, *v);
            }
        });
        return l;
    }

    void visit(const Provide *op) override {
        if (op->name == func) {
            internal_assert(dim < (int)op->args.size());
            lanes = std::max(lanes, lanes_of(op->args[dim]));
        }
        IRVisitor::visit(op);
    }

    void visit(const Call *op) override {
        if (op->name == func &&
            op->call_type == Call::Halide) {
            internal_assert(dim < (int)op->args.size());
            lanes = std::max(lanes, lanes_of(op->args[dim]));
        }
        IRVisitor::visit(op);
    }

    std::optional<int64_t> as_constant(const Expr &e) const {
        return as_const_int(simplify(substitute(constants, e)));
    }

    template<typename LetOrLetStmt>
    void visit_let(const LetOrLetStmt *op) {
        op->value.accept(this);
        int l = lanes_of(op->value);
        ScopedBinding<int> bind(l > 0, vector_lanes, op->name, l);
        auto c = op->value.type() == Int(32) ? as_constant(op->value) : std::nullopt;
        auto old = constants.find(op->name);
        Expr old_value = old == constants.end() ? Expr() : old->second;
        if (c) {
            constants[op->name] = (int)*c;
        } else {
            constants.erase(op->name);
        }
        op->body.accept(this);
        if (old_value.defined()) {
            constants[op->name] = old_value;
        } else {
            constants.erase(op->name);
        }
    }

    void visit(const Let *op) override {
        visit_let(op);
    }

    void visit(const LetStmt *op) override {
        visit_let(op);
    }

    void visit(const For *op) override {
        int l = 0;
        if (op->for_type == ForType::Vectorized) {
            auto e = as_constant(op->extent());
            l = e ? (int)*e : 1;
        }
        ScopedBinding<int> bind(l > 0, vector_lanes, op->name, l);
        IRVisitor::visit(op);
    }

    Scope<int> vector_lanes;
    std::map<string, Expr> constants;
    const string &func;
    int dim;

public:
    // The widest vectorized loop the accesses along dim depend on, or zero.
    int lanes = 0;
    VectorAccessOfFoldedDim(const string &func, int dim)
        : func(func), dim(dim) {
    }
};

// Attempt to fold the storage of a particular function in a statement
class AttemptStorageFoldingOfFunction : public IRMutator {
    Function func;
    bool explicit_only;

    using IRMutator::visit;

    Stmt visit(const ProducerConsumer *op) override {
        if (op->name == func.name()) {
            // Can't proceed into the pipeline for this func
            return op;
        } else {
            return IRMutator::visit(op);
        }
    }

    bool found_sliding_marker = false;
    Expr visit(const Call *op) override {
        if (op->is_intrinsic(Call::sliding_window_marker)) {
            internal_assert(op->args.size() == 2);
            const StringImm *name = op->args[0].as<StringImm>();
            internal_assert(name);
            if (name->value == func.name()) {
                found_sliding_marker = true;
            }
        }
        return op;
    }

    // Both branches of an if that each produce the func, e.g. two
    // specializations, share one allocation, so they must fold it identically.
    Stmt visit(const IfThenElse *op) override {
        if (!op->else_case.defined() ||
            count_producers(op->then_case, func.name()) == 0 ||
            count_producers(op->else_case, func.name()) == 0) {
            return IRMutator::visit(op);
        }
        vector<Fold> before = std::move(dims_folded);
        bool marker_before = found_sliding_marker;

        dims_folded.clear();
        Stmt then_case = mutate(op->then_case);
        vector<Fold> then_folds = std::move(dims_folded);
        bool then_marker = found_sliding_marker;

        dims_folded.clear();
        found_sliding_marker = marker_before;
        Stmt else_case = mutate(op->else_case);
        vector<Fold> else_folds = std::move(dims_folded);

        auto same_folds = [](const vector<Fold> &a, const vector<Fold> &b) {
            auto key = [](const vector<Fold> &folds) {
                map<int, Expr> m;
                for (const Fold &f : folds) {
                    m.emplace(f.dim, f.factor);
                }
                return m;
            };
            map<int, Expr> ka = key(a), kb = key(b);
            return ka.size() == kb.size() &&
                   std::equal(ka.begin(), ka.end(), kb.begin(),
                              [](const auto &x, const auto &y) {
                                  return x.first == y.first && can_prove(x.second == y.second);
                              });
        };

        dims_folded = std::move(before);
        if (!same_folds(then_folds, else_folds)) {
            debug(3) << "Not folding " << func.name()
                     << " because the branches of an if would fold it differently\n";
            found_sliding_marker = marker_before;
            return op;
        }
        found_sliding_marker |= then_marker;
        dims_folded.insert(dims_folded.end(), then_folds.begin(), then_folds.end());
        dims_folded.insert(dims_folded.end(), else_folds.begin(), else_folds.end());
        return IfThenElse::make(op->condition, then_case, else_case);
    }

    Stmt visit(const Block *op) override {
        Stmt first = mutate(op->first);
        if (found_sliding_marker) {
            return Block::make(first, op->rest);
        } else {
            return Block::make(first, mutate(op->rest));
        }
    }

    // The serial loops we're inside of, outermost first.
    vector<std::pair<string, Interval>> loop_stack;

    // Fold the storage of func over a variable that steps by one each
    // iteration of a loop. That is usually the loop variable, but may be a
    // dimension built from it and some of the loops outside it (digits), in
    // which case only the dimensions of the footprint that move with it alone
    // can be folded.
    Stmt fold_over(const string &name, const Interval &var_bounds, const Stmt &orig_body,
                   const std::function<Stmt(const Stmt &)> &rebuild,
                   const Scope<> &digits) {
        Stmt body = orig_body;

        // A footprint that depends on a condition on the loop variable or the
        // digits, such as a sliding window's warm-up guard, can't be folded,
        // so take the union of both sides of any such condition. A condition
        // that also involves an inner loop's variable instead bounds that
        // loop.
        Scope<> inner_loops;
        Stmt unconditional = mutate_with(
            body,
            [&](auto *self, const For *op) {
                ScopedBinding<> bind(inner_loops, op->name);
                return self->visit_base(op);
            },
            [&](auto *self, const IfThenElse *op) {
                Stmt then_case = self->mutate(op->then_case);
                Stmt else_case = self->mutate(op->else_case);
                if ((!expr_uses_var(op->condition, name) && !expr_uses_vars(op->condition, digits)) ||
                    expr_uses_vars(op->condition, inner_loops)) {
                    return IfThenElse::make(op->condition, then_case, else_case);
                }
                return else_case.defined() ? Block::make(then_case, else_case) : then_case;
            });

        Box provided = box_provided(unconditional, func.name());
        Box required = box_required(unconditional, func.name());
        // For storage folding, we don't care about conditional reads.
        required.used = Expr();
        Box box = box_union(provided, required);

        Expr loop_var = Variable::make(Int(32), name);

        string dynamic_footprint;

        Scope<Interval> bounds;
        bounds.push(name, var_bounds);

        HasExternConsumer has_extern_consumer(func.name());
        body.accept(&has_extern_consumer);

        // Try each dimension in turn from outermost in
        for (size_t i = box.size(); i > 0; i--) {
            int dim = (int)(i - 1);

            if (!box[dim].is_bounded()) {
                continue;
            }

            // Deliberately not CSE'd independently. Doing that gives the min
            // and the max divergent let bindings for the same subexpression,
            // which stops the terms they have in common from cancelling when
            // we take their difference below.
            Expr min = simplify(remove_likelies(box[dim].min));
            Expr max = simplify(remove_likelies(box[dim].max));

            if (is_const(min) || is_const(max)) {
                debug(3) << "\nNot considering folding " << func.name()
                         << " over for loop over " << name
                         << " dimension " << i - 1 << "\n"
                         << " because the min or max are constants."
                         << "Min: " << min << "\n"
                         << "Max: " << max << "\n";
                continue;
            }

            Expr min_provided, max_provided, min_required, max_required;
            if (func.schedule().async() && !explicit_only) {
                if (!provided.empty()) {
                    min_provided = simplify(provided[dim].min);
                    max_provided = simplify(provided[dim].max);
                }
                if (!required.empty()) {
                    min_required = simplify(required[dim].min);
                    max_required = simplify(required[dim].max);
                }
            }

            auto uses_digits = [&](const Expr &e) {
                return e.defined() && expr_uses_vars(e, digits);
            };
            if (uses_digits(min) || uses_digits(max) ||
                uses_digits(min_provided) || uses_digits(max_provided) ||
                uses_digits(min_required) || uses_digits(max_required)) {
                debug(3) << "\nNot considering folding " << func.name()
                         << " over " << name << " dimension " << i - 1
                         << " because the footprint moves with the loops "
                         << name << " is built from, not just with " << name << "\n";
                continue;
            }
            string sema_name = func.name() + ".folding_semaphore." + unique_name('_');
            Expr sema_var = Variable::make(type_of<halide_semaphore_t *>(), sema_name);

            // Consider the initial iteration and steady state
            // separately for all these proofs.
            Expr loop_var = Variable::make(Int(32), name);
            Expr steady_state = (var_bounds.min < loop_var);

            // Take the difference before CSE, so that the terms the two ends
            // have in common cancel rather than being hidden behind lets.
            Expr diff = max - min;
            Expr initial_diff = substitute(name, var_bounds.min,
                                           substitute(steady_state, const_false(), diff));
            Expr extent_expr = (Max::make(substitute(steady_state, const_true(), diff),
                                          initial_diff) +
                                1);
            Expr extent = simplify(common_subexpression_elimination(extent_expr), bounds);

            // The simplifier can't cancel promises across the two ends of a
            // clamped index, so also try without them, and take whichever
            // bounds more tightly. A promise can be the only thing bounding an
            // index.
            Expr no_promises = remove_promises(extent_expr);
            if (!no_promises.same_as(extent_expr)) {
                Expr stripped =
                    simplify(common_subexpression_elimination(no_promises), bounds);
                Expr a = find_constant_bound(extent, Direction::Upper, bounds);
                Expr b = find_constant_bound(stripped, Direction::Upper, bounds);
                if (b.defined() && (!a.defined() || can_prove(b < a))) {
                    extent = stripped;
                }
            }

            const string &arg = func.args()[dim];
            if (storage_arg_was_split(func, arg)) {
                continue;
            }

            // Find the StorageDim corresponding to this unsplit arg.
            const std::vector<StorageDim> &storage_dims = func.schedule().storage_dims();
            auto storage_dim_i = std::find_if(storage_dims.begin(), storage_dims.end(),
                                              [&](const StorageDim &i) { return i.var == arg; });
            internal_assert(storage_dim_i != storage_dims.end());
            const StorageDim &storage_dim = *storage_dim_i;

            Expr explicit_factor;
            if (!is_pure(min) ||
                !is_pure(max) ||
                has_extern_consumer.result ||
                expr_uses_var(min, name) ||
                expr_uses_var(max, name)) {
                // We only use the explicit fold factor if the fold is
                // relevant for this loop. If the fold isn't relevant
                // for this loop, the added asserts will be too
                // conservative.
                explicit_factor = storage_dim.fold_factor;
            }

            debug(3) << "\nConsidering folding " << func.name()
                     << " over for loop over " << name
                     << " dimension " << i - 1 << "\n"
                     << "Min: " << min << "\n"
                     << "Max: " << max << "\n"
                     << "Extent: " << extent << "\n"
                     << "explicit_factor: " << explicit_factor << "\n";

            // First, attempt to detect if the loop is monotonically
            // increasing or decreasing (if we allow automatic folding).
            bool can_fold_forwards = false, can_fold_backwards = false;

            if (!explicit_only) {
                // We can't clobber data that will be read later. Either end
                // advancing is enough: the footprint always fits in extent
                // values, so either way everything live occupies distinct
                // residues.
                can_fold_forwards = (is_monotonic(min, name) == Monotonic::Increasing) ||
                                    (is_monotonic(max, name) == Monotonic::Increasing);
                can_fold_backwards = (is_monotonic(max, name) == Monotonic::Decreasing) ||
                                     (is_monotonic(min, name) == Monotonic::Decreasing);
                if (func.schedule().async()) {
                    // Our semaphore acquire primitive can't take
                    // negative values, so we can't un-acquire slots
                    // in the circular buffer.
                    can_fold_forwards &= (is_monotonic(max_provided, name) == Monotonic::Increasing);
                    can_fold_backwards &= (is_monotonic(min_provided, name) == Monotonic::Decreasing);
                    // We need to be able to analyze the required footprint to
                    // know how much to release, and the amount released each
                    // iteration can't be negative either.
                    can_fold_forwards &= min_required.defined() &&
                                         is_monotonic(min_required, name) == Monotonic::Increasing;
                    can_fold_backwards &= max_required.defined() &&
                                          is_monotonic(max_required, name) == Monotonic::Decreasing;
                }
            }

            // Uncomment to pretend that static analysis always fails (for testing)
            // can_fold_forwards = can_fold_backwards = false;

            if (!can_fold_forwards && !can_fold_backwards) {
                // The dynamic tracking steps its counters back after the loop,
                // by the whole extent, which is only right if the loop covers
                // the whole of it by itself.
                if (explicit_factor.defined() && digits.size() == 0) {
                    // If we didn't find a monotonic dimension, and we
                    // have an explicit fold factor, we need to
                    // dynamically check that the min/max do in fact
                    // monotonically increase/decrease. We'll allocate
                    // some stack space to store the valid footprint,
                    // update it outside produce nodes, and check it
                    // outside consume nodes.

                    string head, tail;
                    if (func.schedule().async()) {
                        // If we're async, we need to keep a separate
                        // counter for the producer and consumer. They
                        // are coupled by a semaphore. The counter
                        // represents the max index the producer may
                        // write to. The invariant is that the
                        // semaphore count is the difference between
                        // the counters. So...
                        //
                        // when folding forwards,  semaphore == head - tail
                        // when folding backwards, semaphore == tail - head
                        //
                        // We'll initialize to head = tail, and
                        // semaphore = 0. Every time the producer or
                        // consumer wants to move the counter, it must
                        // also acquire or release the semaphore to
                        // prevent them from diverging too far.
                        dynamic_footprint = unique_name("fold") + "." + func.name() + "." + name + ".semaphore";
                        head = dynamic_footprint + ".head";
                        tail = dynamic_footprint + ".tail";
                    } else {
                        dynamic_footprint = unique_name("fold") + "." + func.name() + "." + name + ".head";
                        head = tail = dynamic_footprint;
                    }

                    body = InjectFoldingCheck(func,
                                              head, tail,
                                              name,
                                              sema_var,
                                              dim,
                                              storage_dim)(body);

                    if (storage_dim.fold_forward) {
                        can_fold_forwards = true;
                    } else {
                        can_fold_backwards = true;
                    }
                } else {
                    // Can't do much with this dimension
                    if (!explicit_only) {
                        debug(3) << "Not folding because loop min or max not monotonic in the loop variable\n"
                                 << "min = " << min << "\n"
                                 << "max = " << max << "\n";
                    } else {
                        debug(3) << "Not folding because there is no explicit storage folding factor\n";
                    }
                    continue;
                }
            }

            internal_assert(can_fold_forwards || can_fold_backwards);

            Expr factor;
            if (explicit_factor.defined()) {
                if (dynamic_footprint.empty() && !func.schedule().async()) {
                    // We were able to prove monotonicity
                    // statically, but we may need a runtime
                    // assertion for maximum extent. In many cases
                    // it will simplify away. For async schedules
                    // it gets dynamically tracked anyway.
                    Expr error = Call::make(Int(32), "halide_error_fold_factor_too_small",
                                            {func.name(), storage_dim.var, explicit_factor, name, extent},
                                            Call::Extern);
                    body = Block::make(AssertStmt::make(extent <= explicit_factor, error), body);
                }
                factor = explicit_factor;
            } else {
                // The max of the extent over all values of the loop variable must be a constant
                Scope<Interval> scope;
                scope.push(name, var_bounds);
                Expr max_extent = find_constant_bound(extent, Direction::Upper, scope);
                scope.pop(name);

                // A power of two makes the modulus cheap. A fold in registers
                // is indexed by constants instead, so rounding up would only
                // waste registers.
                bool exact = func.schedule().memory_type() == MemoryType::Register;
                const int max_fold = 1024;
                auto const_max_extent = as_const_int(max_extent);
                if (const_max_extent && *const_max_extent <= max_fold) {
                    factor = exact ? static_cast<int>(*const_max_extent) :
                                     static_cast<int>(next_power_of_two(*const_max_extent));
                } else {
                    // Try a little harder to find a bounding power of two
                    int e = max_fold * 2;
                    bool success = false;
                    while (e > 0 && can_prove(extent <= e / 2)) {
                        success = true;
                        e /= 2;
                    }
                    if (success && exact) {
                        int lo = e / 2 + 1;
                        while (lo < e) {
                            int mid = (lo + e) / 2;
                            if (can_prove(extent <= mid)) {
                                e = mid;
                            } else {
                                lo = mid + 1;
                            }
                        }
                    }
                    if (success) {
                        factor = e;
                    } else {
                        debug(3) << "Not folding because extent not bounded by a constant not greater than " << max_fold << "\n"
                                 << "extent = " << extent << "\n"
                                 << "max extent = " << max_extent << "\n";
                        // Try the next dimension
                        continue;
                    }
                }
            }

            internal_assert(factor.defined());

            if (!explicit_factor.defined()) {
                VectorAccessOfFoldedDim vector_access_of_folded_dim{func.name(), dim};
                body.accept(&vector_access_of_folded_dim);
                int lanes = vector_access_of_folded_dim.lanes;
                if (func.schedule().memory_type() == MemoryType::Register) {
                    // Folded registers get rotated so that every access has
                    // constant indices. A multiple of the vector width lets
                    // the rotation move whole vectors.
                    if (lanes > 1) {
                        auto f = as_const_int(factor);
                        internal_assert(f);
                        factor = (int)(((*f + lanes - 1) / lanes) * lanes);
                    }
                } else if (lanes > 0) {
                    user_warning
                        << "Not folding Func " << func.name() << " along dimension " << func.args()[dim]
                        << " because there is vectorized access to that Func in that dimension and "
                        << "storage folding was not explicitly requested in the schedule. In previous "
                        << "versions of Halide this would have folded with factor " << factor
                        << ". To restore the old behavior add " << func.name()
                        << ".fold_storage(" << func.args()[dim] << ", " << factor
                        << ") to your schedule.\n";
                    // Try the next dimension
                    continue;
                }
            }

            debug(3) << "Proceeding with factor " << factor << "\n";

            Fold fold = {(int)i - 1, factor};
            dims_folded.push_back(fold);
            {
                string head;
                if (!dynamic_footprint.empty() && func.schedule().async()) {
                    head = dynamic_footprint + ".head";
                } else {
                    head = dynamic_footprint;
                }
                body = FoldStorageOfFunction(func.name(), (int)i - 1, factor, head)(body);
            }

            // If the producer is async, it can run ahead by
            // some amount controlled by a semaphore.
            if (func.schedule().async()) {
                Semaphore sema;
                sema.name = sema_name;
                sema.var = sema_var;
                sema.init = 0;

                if (dynamic_footprint.empty()) {
                    // We are going to do the sem acquires and releases using static analysis of the boxes accessed.
                    sema.init = factor;
                    // Do the analysis of how much to acquire and release statically
                    Expr to_acquire, to_release, lead;
                    if (can_fold_forwards) {
                        Expr max_provided_prev = substitute(name, loop_var - 1, max_provided);
                        Expr min_required_next = substitute(name, loop_var + 1, min_required);
                        to_acquire = max_provided - max_provided_prev;  // This is the first time we use these entries
                        to_release = min_required_next - min_required;  // This is the last time we use these entries
                        lead = max_provided - min_required;
                    } else {
                        internal_assert(can_fold_backwards);
                        Expr min_provided_prev = substitute(name, loop_var - 1, min_provided);
                        Expr max_required_next = substitute(name, loop_var + 1, max_required);
                        to_acquire = min_provided_prev - min_provided;  // This is the first time we use these entries
                        to_release = max_required - max_required_next;  // This is the last time we use these entries
                        lead = max_required - min_provided;
                    }

                    // On the first iteration, we need to acquire the extent of the region shared
                    // between the producer and consumer. On the last iteration we release
                    // everything still held. The extent can depend on the loop variable, so
                    // that's the first extent adjusted by how far the producer has pulled
                    // ahead of the consumer since then.
                    Expr first_extent = substitute(name, var_bounds.min, extent);
                    to_acquire = select(loop_var > var_bounds.min, to_acquire, first_extent);
                    to_release = select(loop_var < var_bounds.max, to_release,
                                        first_extent + lead - substitute(name, var_bounds.min, lead));

                    // We may need dynamic assertions that a positive
                    // amount of the semaphore is acquired/released,
                    // and that the semaphore is initialized to a
                    // positive value. If we are able to prove it,
                    // these checks will simplify away.
                    string to_release_name = unique_name('t');
                    Expr to_release_var = Variable::make(Int(32), to_release_name);
                    string to_acquire_name = unique_name('t');
                    Expr to_acquire_var = Variable::make(Int(32), to_acquire_name);

                    Expr bad_fold_error =
                        Call::make(Int(32), "halide_error_bad_fold",
                                   {func.name(), storage_dim.var, name},
                                   Call::Extern);

                    Expr release_producer =
                        Call::make(Int(32), "halide_semaphore_release", {sema.var, to_release_var}, Call::Extern);
                    Stmt release = Evaluate::make(release_producer);
                    Stmt check_release = AssertStmt::make(to_release_var >= 0 && to_release <= factor, bad_fold_error);
                    release = Block::make(check_release, release);
                    release = LetStmt::make(to_release_name, to_release, release);

                    Stmt check_acquire = AssertStmt::make(to_acquire_var >= 0 && to_acquire_var <= factor, bad_fold_error);

                    body = Block::make(body, release);
                    body = Acquire::make(sema.var, to_acquire_var, body);
                    body = Block::make(check_acquire, body);
                    body = LetStmt::make(to_acquire_name, to_acquire, body);
                } else {
                    // We injected runtime tracking and semaphore logic already
                }
                dims_folded.back().semaphore = sema;
            }

            if (!dynamic_footprint.empty()) {
                if (func.schedule().async()) {
                    dims_folded.back().head = dynamic_footprint + ".head";
                    dims_folded.back().tail = dynamic_footprint + ".tail";
                } else {
                    dims_folded.back().head = dynamic_footprint;
                    dims_folded.back().tail.clear();
                }
                dims_folded.back().fold_forward = storage_dim.fold_forward;
            }

            Expr min_next = substitute(name, loop_var + 1, min);

            if (can_prove(max < min_next)) {
                // There's no overlapping usage between loop
                // iterations, so we can continue to search
                // for further folding opportunities
                // recursively.
            } else if (!body.same_as(orig_body)) {
                break;
            } else {
                debug(3) << "Not folding because loop min or max not monotonic in the loop variable\n"
                         << "min = " << min << "\n"
                         << "max = " << max << "\n";
                break;
            }
        }

        // Attempt to fold an inner loop. This will bail out if it encounters a
        // ProducerConsumer node for the func, or if it hits a sliding window
        // marker. A marker only stops the search within its own loop body.
        ScopedValue<bool> restore_marker(found_sliding_marker);
        body = mutate(body);

        Stmt stmt = rebuild(body);

        if (func.schedule().async() && !dynamic_footprint.empty()) {
            // Step the counters backwards over the entire extent of
            // the realization, in case we're in an inner loop and are
            // going to run this loop again with the same
            // semaphore. Our invariant is that the difference between
            // the two counters is the semaphore.
            //
            // Doing this instead of synchronizing and resetting the
            // counters and semaphores lets producers advance to the
            // next scanline while a consumer is still on the last few
            // pixels of the previous scanline.

            Expr head = Load::make(Int(32), dynamic_footprint + ".head", 0);
            Expr tail = Load::make(Int(32), dynamic_footprint + ".tail", 0);
            Expr extent = Variable::make(Int(32), func.name() + ".extent." + std::to_string(storage_position(func, dims_folded.back().dim)));
            Expr step = extent + dims_folded.back().factor;
            Stmt reset_head = Store::make(dynamic_footprint + ".head_next", head - step, 0);
            Stmt reset_tail = Store::make(dynamic_footprint + ".tail_next", tail - step, 0);
            stmt = Block::make({stmt, reset_head, reset_tail});
        }
        return stmt;
    }

    Stmt visit(const For *op) override {
        if (op->for_type != ForType::Serial && op->for_type != ForType::Unrolled) {
            // We can't proceed into a parallel for loop.

            // TODO: If there's no overlap between the region touched
            // by the threads as this loop counter varies
            // (i.e. there's no cross-talk between threads), then it's
            // safe to proceed.
            return op;
        }
        loop_stack.emplace_back(op->name, Interval(op->min, op->max));
        Stmt result = fold_at_loop(op);
        loop_stack.pop_back();
        return result;
    }

    Stmt fold_at_loop(const For *op) {
        // Sliding window marks what it slid this func over. Usually that's a
        // loop variable, but it may be a dimension built from several loops,
        // in which case the marker sits inside the innermost of them and its
        // value is written in terms of all of them.
        Expr slid_over;
        bool builds_slid_over = false;
        int depth = 0;
        visit_with(
            op->body,
            [&](auto *self, const For *f) {
                depth++;
                self->visit_base(f);
                depth--;
            },
            [&](auto *self, const Call *c) {
                if (c->is_intrinsic(Call::sliding_window_marker) &&
                    c->args[0].as<StringImm>()->value == func.name() &&
                    expr_uses_var(c->args[1], op->name)) {
                    if (depth > 0) {
                        builds_slid_over = true;
                    } else if (!slid_over.defined()) {
                        slid_over = c->args[1];
                    }
                }
                self->visit_base(c);
            });

        if (builds_slid_over) {
            // Folding over this loop would measure the footprint over a whole
            // iteration of it, which is more than is ever live. Fold over the
            // dimension at the innermost loop it's built from instead.
            return IRMutator::visit(op);
        }

        const Variable *slid_over_var = slid_over.as<Variable>();
        if (!slid_over.defined() || (slid_over_var && slid_over_var->name == op->name)) {
            return fold_over(op->name, Interval(op->min, op->max), op->body, [&](const Stmt &b) { return op->with(op->min, op->max, b); }, Scope<>());
        }

        // Fold over the dimension instead of the loop variable. Sliding window
        // only slides over a dimension that steps by one as the loops run, so
        // the previous value of it is the previous iteration, but it also has
        // to move one-for-one with this loop.
        Expr loop_var = Variable::make(Int(32), op->name);
        Expr base = simplify(slid_over - loop_var);
        if (expr_uses_var(base, op->name)) {
            debug(3) << "Not folding " << func.name() << " over " << slid_over
                     << " because it doesn't move one-for-one with " << op->name << "\n";
            return IRMutator::visit(op);
        }

        Scope<> digits;
        Expr lo = slid_over, hi = slid_over;
        for (auto it = loop_stack.rbegin(); it != loop_stack.rend(); it++) {
            if (it->first != op->name && expr_uses_var(slid_over, it->first)) {
                digits.push(it->first);
            }
            lo = substitute(it->first, it->second.min, lo);
            hi = substitute(it->first, it->second.max, hi);
        }

        string name = unique_name('t');
        Stmt body = substitute(op->name, Variable::make(Int(32), name) - base, op->body);
        return fold_over(name, Interval(simplify(lo), simplify(hi)), body, [&](const Stmt &b) {
                             if (b.same_as(body)) {
                                 return Stmt(op);
                             }
                             return op->with(op->min, op->max, LetStmt::make(name, slid_over, b)); }, digits);
    }

public:
    struct Fold {
        int dim;
        Expr factor;
        Semaphore semaphore;
        string head, tail;
        bool fold_forward;
    };
    vector<Fold> dims_folded;

    AttemptStorageFoldingOfFunction(Function f, bool explicit_only)
        : func(std::move(f)), explicit_only(explicit_only) {
    }
};

// Look for opportunities for storage folding in a statement
class StorageFolding : public IRMutator {
    const map<string, Function> &env;

    using IRMutator::visit;

    Stmt visit(const Realize *op) override {
        Stmt body = mutate(op->body);

        // Get the function associated with this realization, which
        // contains the explicit fold directives from the schedule.
        auto func_it = env.find(op->name);
        Function func = func_it != env.end() ? func_it->second : Function();

        // Don't attempt automatic storage folding if there is
        // more than one produce node for this func.
        bool explicit_only = count_producers(body, op->name) != 1;
        AttemptStorageFoldingOfFunction folder(func, explicit_only);
        if (explicit_only) {
            debug(3) << "Attempting to fold " << op->name << " explicitly\n";
        } else {
            debug(3) << "Attempting to fold " << op->name << " automatically or explicitly\n";
        }
        body = folder(body);

        // If the user explicitly requested storage folding via Func::fold_storage,
        // storage folding may have bailed out before reaching the correct loop.
        // Throw an error if the user's storage folding was not applied.
        const std::vector<std::string> &args = func.args();
        for (const StorageDim &sd : func.schedule().storage_dims()) {
            if (!sd.fold_factor.defined()) {
                continue;
            }
            auto arg_it = std::find(args.begin(), args.end(), sd.var);
            internal_assert(arg_it != args.end() &&
                            !storage_arg_was_split(func, *arg_it))
                << "fold_storage of Func " << op->name << " along split_storage axis " << sd.var << "\n";
            int d = (int)(arg_it - args.begin());
            bool folded = std::any_of(folder.dims_folded.begin(), folder.dims_folded.end(),
                                      [&](const AttemptStorageFoldingOfFunction::Fold &f) {
                                          return f.dim == d;
                                      });
            // TODO: Root cause analysis for why folding failed
            user_assert(folded)
                << "Explicit storage folding of Func " << op->name
                << " along dimension " << sd.var << " with fold factor "
                << sd.fold_factor << " was requested via fold_storage(), "
                << "but storage folding did not attempt to fold that dimension.\n"
                << "Some common causes include: the inner loop over " << sd.var << " may be nested "
                << "inside a parallel loop or sliding-window loop, "
                << "the bounds on the inner loop over " << sd.var << " may be constant, or "
                << sd.var << " may not have a corresponding inner loop to fold over.";
        }

        if (body.same_as(op->body)) {
            return op;
        } else if (folder.dims_folded.empty()) {
            return op->with(op->bounds, op->condition, body);
        } else {
            Region bounds = op->bounds;

            // Collapse down the extent in the folded dimension
            for (const auto &dim : folder.dims_folded) {
                int d = dim.dim;
                Expr f = dim.factor;
                internal_assert(d >= 0 &&
                                d < (int)bounds.size());
                bounds[d] = Range(0, f);
            }

            Stmt stmt = op->with(bounds, op->condition, body);

            // Each fold may have an associated semaphore that needs initialization, along with some counters
            for (const auto &fold : folder.dims_folded) {
                auto sema = fold.semaphore;
                if (sema.var.defined()) {
                    Expr sema_space = Call::make(type_of<halide_semaphore_t *>(), "halide_make_semaphore",
                                                 {sema.init}, Call::Extern);
                    stmt = LetStmt::make(sema.name, sema_space, stmt);
                }
                Expr init;
                if (fold.fold_forward) {
                    init = op->bounds[fold.dim].min;
                } else {
                    init = op->bounds[fold.dim].min + op->bounds[fold.dim].extent - 1;
                }
                if (!fold.head.empty()) {
                    stmt = Block::make(Store::make(fold.head + "_next", init, 0), stmt);
                    stmt = Allocate::make(fold.head + "_next", Int(32), MemoryType::Stack, {}, const_true(), stmt);
                    stmt = Block::make(Store::make(fold.head, init, 0), stmt);
                    stmt = Allocate::make(fold.head, Int(32), MemoryType::Stack, {}, const_true(), stmt);
                }
                if (!fold.tail.empty()) {
                    internal_assert(func.schedule().async()) << "Expected a single counter for synchronous folding";
                    stmt = Block::make(Store::make(fold.tail + "_next", init, 0), stmt);
                    stmt = Allocate::make(fold.tail + "_next", Int(32), MemoryType::Stack, {}, const_true(), stmt);
                    stmt = Block::make(Store::make(fold.tail, init, 0), stmt);
                    stmt = Allocate::make(fold.tail, Int(32), MemoryType::Stack, {}, const_true(), stmt);
                }
            }

            return stmt;
        }
    }

public:
    StorageFolding(const map<string, Function> &env)
        : env(env) {
    }
};

class RemoveSlidingWindowMarkers : public IRMutator {
    using IRMutator::visit;
    Expr visit(const Call *op) override {
        if (op->is_intrinsic(Call::sliding_window_marker)) {
            return make_zero(op->type);
        } else {
            return IRMutator::visit(op);
        }
    }
};

}  // namespace

Stmt storage_folding(const Stmt &s, const std::map<std::string, Function> &env) {
    Stmt stmt = StorageFolding(env)(s);
    stmt = RemoveSlidingWindowMarkers()(stmt);
    return stmt;
}

}  // namespace Internal
}  // namespace Halide
