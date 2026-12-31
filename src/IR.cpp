#include "IR.h"

#include "IRMutator.h"
#include "IROperator.h"
#include "IRPrinter.h"
#include "IRVisitor.h"
#include <algorithm>
#include <functional>
#include <numeric>
#include <optional>
#include <string_view>
#include <utility>

namespace Halide {
namespace Internal {

namespace {

bool all_same_as(const std::vector<Expr> &a, const std::vector<Expr> &b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); i++) {
        if (!a[i].same_as(b[i])) {
            return false;
        }
    }
    return true;
}

bool all_same_as(const Region &a, const Region &b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); i++) {
        if (!a[i].min.same_as(b[i].min) || !a[i].extent.same_as(b[i].extent)) {
            return false;
        }
    }
    return true;
}

}  // namespace

Expr Cast::make(Type t, Expr v) {
    internal_assert(v.defined()) << "Cast of undefined\n";
    internal_assert(t.lanes() == v.type().lanes()) << "Cast may not change vector widths\n";

    Cast *node = new Cast;
    node->type = t;
    node->set_hash(combine_hash(v.hash(), t.hash()));
    node->value = std::move(v);
    return node;
}

Expr Reinterpret::make(Type t, Expr v) {
    user_assert(v.defined()) << "reinterpret of undefined Expr\n";
    int from_bits = v.type().bits() * v.type().lanes();
    int to_bits = t.bits() * t.lanes();
    user_assert(from_bits == to_bits)
        << "Reinterpret cast from type " << v.type()
        << " which has " << from_bits
        << " bits, to type " << t
        << " which has " << to_bits << " bits\n";

    Reinterpret *node = new Reinterpret;
    node->type = t;
    node->set_hash(combine_hash(v.hash(), t.hash()));
    node->value = std::move(v);
    return node;
}

Expr Add::make(Expr a, Expr b) {
    internal_assert(a.defined()) << "Add of undefined\n";
    internal_assert(b.defined()) << "Add of undefined\n";
    internal_assert(a.type() == b.type()) << "Add of mismatched types\n";

    Add *node = new Add;
    node->type = a.type();
    node->set_hash(combine_hash(a.hash(), b.hash()));
    node->a = std::move(a);
    node->b = std::move(b);
    return node;
}

Expr Sub::make(Expr a, Expr b) {
    internal_assert(a.defined()) << "Sub of undefined\n";
    internal_assert(b.defined()) << "Sub of undefined\n";
    internal_assert(a.type() == b.type()) << "Sub of mismatched types\n";

    Sub *node = new Sub;
    node->type = a.type();
    node->set_hash(combine_hash(a.hash(), b.hash()));
    node->a = std::move(a);
    node->b = std::move(b);
    return node;
}

Expr Mul::make(Expr a, Expr b) {
    internal_assert(a.defined()) << "Mul of undefined\n";
    internal_assert(b.defined()) << "Mul of undefined\n";
    internal_assert(a.type() == b.type()) << "Mul of mismatched types\n";

    Mul *node = new Mul;
    node->type = a.type();
    node->set_hash(combine_hash(a.hash(), b.hash()));
    node->a = std::move(a);
    node->b = std::move(b);
    return node;
}

Expr Div::make(Expr a, Expr b) {
    internal_assert(a.defined()) << "Div of undefined\n";
    internal_assert(b.defined()) << "Div of undefined\n";
    internal_assert(a.type() == b.type()) << "Div of mismatched types\n";

    Div *node = new Div;
    node->type = a.type();
    node->set_hash(combine_hash(a.hash(), b.hash()));
    node->a = std::move(a);
    node->b = std::move(b);
    return node;
}

Expr Mod::make(Expr a, Expr b) {
    internal_assert(a.defined()) << "Mod of undefined\n";
    internal_assert(b.defined()) << "Mod of undefined\n";
    internal_assert(a.type() == b.type()) << "Mod of mismatched types\n";

    Mod *node = new Mod;
    node->type = a.type();
    node->set_hash(combine_hash(a.hash(), b.hash()));
    node->a = std::move(a);
    node->b = std::move(b);
    return node;
}

Expr Min::make(Expr a, Expr b) {
    internal_assert(a.defined()) << "Min of undefined\n";
    internal_assert(b.defined()) << "Min of undefined\n";
    internal_assert(a.type() == b.type()) << "Min of mismatched types\n";

    Min *node = new Min;
    node->type = a.type();
    node->set_hash(combine_hash(a.hash(), b.hash()));
    node->a = std::move(a);
    node->b = std::move(b);
    return node;
}

Expr Max::make(Expr a, Expr b) {
    internal_assert(a.defined()) << "Max of undefined\n";
    internal_assert(b.defined()) << "Max of undefined\n";
    internal_assert(a.type() == b.type()) << "Max of mismatched types\n";

    Max *node = new Max;
    node->type = a.type();
    node->set_hash(combine_hash(a.hash(), b.hash()));
    node->a = std::move(a);
    node->b = std::move(b);
    return node;
}

Expr EQ::make(Expr a, Expr b) {
    internal_assert(a.defined()) << "EQ of undefined\n";
    internal_assert(b.defined()) << "EQ of undefined\n";
    internal_assert(a.type() == b.type()) << "EQ of mismatched types\n";

    EQ *node = new EQ;
    node->type = Bool(a.type().lanes());
    node->set_hash(combine_hash(a.hash(), b.hash()));
    node->a = std::move(a);
    node->b = std::move(b);
    return node;
}

Expr NE::make(Expr a, Expr b) {
    internal_assert(a.defined()) << "NE of undefined\n";
    internal_assert(b.defined()) << "NE of undefined\n";
    internal_assert(a.type() == b.type()) << "NE of mismatched types\n";

    NE *node = new NE;
    node->type = Bool(a.type().lanes());
    node->set_hash(combine_hash(a.hash(), b.hash()));
    node->a = std::move(a);
    node->b = std::move(b);
    return node;
}

Expr LT::make(Expr a, Expr b) {
    internal_assert(a.defined()) << "LT of undefined\n";
    internal_assert(b.defined()) << "LT of undefined\n";
    internal_assert(a.type() == b.type()) << "LT of mismatched types\n";

    LT *node = new LT;
    node->type = Bool(a.type().lanes());
    node->set_hash(combine_hash(a.hash(), b.hash()));
    node->a = std::move(a);
    node->b = std::move(b);
    return node;
}

Expr LE::make(Expr a, Expr b) {
    internal_assert(a.defined()) << "LE of undefined\n";
    internal_assert(b.defined()) << "LE of undefined\n";
    internal_assert(a.type() == b.type()) << "LE of mismatched types\n";

    LE *node = new LE;
    node->type = Bool(a.type().lanes());
    node->set_hash(combine_hash(a.hash(), b.hash()));
    node->a = std::move(a);
    node->b = std::move(b);
    return node;
}

Expr GT::make(Expr a, Expr b) {
    internal_assert(a.defined()) << "GT of undefined\n";
    internal_assert(b.defined()) << "GT of undefined\n";
    internal_assert(a.type() == b.type()) << "GT of mismatched types\n";

    GT *node = new GT;
    node->type = Bool(a.type().lanes());
    node->set_hash(combine_hash(a.hash(), b.hash()));
    node->a = std::move(a);
    node->b = std::move(b);
    return node;
}

Expr GE::make(Expr a, Expr b) {
    internal_assert(a.defined()) << "GE of undefined\n";
    internal_assert(b.defined()) << "GE of undefined\n";
    internal_assert(a.type() == b.type()) << "GE of mismatched types\n";

    GE *node = new GE;
    node->type = Bool(a.type().lanes());
    node->set_hash(combine_hash(a.hash(), b.hash()));
    node->a = std::move(a);
    node->b = std::move(b);
    return node;
}

Expr And::make(Expr a, Expr b) {
    internal_assert(a.defined()) << "And of undefined\n";
    internal_assert(b.defined()) << "And of undefined\n";
    internal_assert(a.type().is_bool()) << "lhs of And is not a bool\n";
    internal_assert(b.type().is_bool()) << "rhs of And is not a bool\n";
    internal_assert(a.type() == b.type()) << "And of mismatched types\n";

    And *node = new And;
    node->type = Bool(a.type().lanes());
    node->set_hash(combine_hash(a.hash(), b.hash()));
    node->a = std::move(a);
    node->b = std::move(b);
    return node;
}

Expr Or::make(Expr a, Expr b) {
    internal_assert(a.defined()) << "Or of undefined\n";
    internal_assert(b.defined()) << "Or of undefined\n";
    internal_assert(a.type().is_bool()) << "lhs of Or is not a bool\n";
    internal_assert(b.type().is_bool()) << "rhs of Or is not a bool\n";
    internal_assert(a.type() == b.type()) << "Or of mismatched types\n";

    Or *node = new Or;
    node->type = Bool(a.type().lanes());
    node->set_hash(combine_hash(a.hash(), b.hash()));
    node->a = std::move(a);
    node->b = std::move(b);
    return node;
}

Expr Not::make(Expr a) {
    internal_assert(a.defined()) << "Not of undefined\n";
    internal_assert(a.type().is_bool()) << "argument of Not is not a bool\n";

    Not *node = new Not;
    node->type = Bool(a.type().lanes());
    node->set_hash(combine_hash(a.hash(), 0));
    node->a = std::move(a);
    return node;
}

Expr Select::make(Expr condition, Expr true_value, Expr false_value) {
    internal_assert(condition.defined()) << "Select of undefined\n";
    internal_assert(true_value.defined()) << "Select of undefined\n";
    internal_assert(false_value.defined()) << "Select of undefined\n";
    internal_assert(condition.type().is_bool()) << "First argument to Select is not a bool: " << condition.type() << "\n";
    internal_assert(false_value.type() == true_value.type()) << "Select of mismatched types\n";
    internal_assert(condition.type().lanes() == true_value.type().lanes())
        << "In Select, vector lanes of condition must be equal to vector lanes of arguments\n";

    Select *node = new Select;
    node->type = true_value.type();
    node->set_hash(combine_hash(condition.hash(),
                                true_value.hash(), false_value.hash()));
    node->condition = std::move(condition);
    node->true_value = std::move(true_value);
    node->false_value = std::move(false_value);
    return node;
}

Expr Load::make(Type type, const std::string &name, Expr index, Buffer<> image, Parameter param, Expr predicate, ModulusRemainder alignment, bool is_streaming) {
    internal_assert(predicate.defined()) << "Load with undefined predicate\n";
    internal_assert(index.defined()) << "Load of undefined\n";
    internal_assert(type.lanes() == index.type().lanes()) << "Vector lanes of Load must match vector lanes of index\n";
    internal_assert(type.lanes() == predicate.type().lanes())
        << "Vector lanes of Load must match vector lanes of predicate\n";

    Load *node = new Load;
    node->type = type;
    node->name = name;
    node->set_hash(combine_hash((uint32_t)std::hash<std::string>{}(name),
                                index.hash(), predicate.hash()));
    node->predicate = std::move(predicate);
    node->index = std::move(index);
    node->image = std::move(image);
    node->param = std::move(param);
    node->alignment = alignment;
    node->is_streaming = is_streaming;
    return node;
}

Expr Load::make(Type type, const std::string &name, Expr index) {
    // Compute the lane count before moving out of index.
    int lanes = type.lanes();
    return make(type, name, std::move(index), Buffer<>(), Parameter(),
                const_true(lanes), ModulusRemainder(), false);
}

Expr Load::with(const Expr &index, const Expr &predicate, ModulusRemainder alignment) const {
    if (index.same_as(this->index) &&
        predicate.same_as(this->predicate) &&
        alignment == this->alignment) {
        return this;
    }
    // The element type is inherited, but the lane count comes from the index.
    Type t = type.with_lanes(index.type().lanes());
    return make(t, name, index, image, param, predicate, alignment, is_streaming);
}

Expr Ramp::make(Expr base, Expr stride, int lanes) {
    internal_assert(base.defined()) << "Ramp of undefined\n";
    internal_assert(stride.defined()) << "Ramp of undefined\n";
    internal_assert(lanes > 1) << "Ramp of lanes <= 1\n";
    internal_assert(stride.type() == base.type()) << "Ramp of mismatched types\n";

    Ramp *node = new Ramp;
    node->type = base.type().with_lanes(lanes * base.type().lanes());
    node->set_hash(combine_hash((uint32_t)lanes,
                                base.hash(), stride.hash()));
    node->base = std::move(base);
    node->stride = std::move(stride);
    node->lanes = lanes;
    return node;
}

Expr Broadcast::make(Expr value, int lanes) {
    internal_assert(value.defined()) << "Broadcast of undefined\n";
    internal_assert(lanes != 1) << "Broadcast of lanes 1\n";

    Broadcast *node = new Broadcast;
    node->type = value.type().with_lanes(lanes * value.type().lanes());
    node->set_hash(combine_hash((uint32_t)lanes, value.hash()));
    node->value = std::move(value);
    node->lanes = lanes;
    return node;
}

Expr Let::make(const std::string &name, Expr value, Expr body) {
    internal_assert(value.defined()) << "Let of undefined\n";
    internal_assert(body.defined()) << "Let of undefined\n";

    Let *node = new Let;
    node->type = body.type();
    node->name = name;
    node->set_hash(combine_hash((uint32_t)std::hash<std::string>{}(name),
                                value.hash(), body.hash()));
    node->value = std::move(value);
    node->body = std::move(body);
    return node;
}

Expr Let::with(const Expr &value, const Expr &body) const {
    if (value.same_as(this->value) && body.same_as(this->body)) {
        return this;
    }
    return make(name, value, body);
}

Stmt LetStmt::make(const std::string &name, Expr value, Stmt body) {
    internal_assert(value.defined()) << "Let of undefined\n";
    internal_assert(body.defined()) << "Let of undefined\n";

    LetStmt *node = new LetStmt;
    node->name = name;
    node->value = std::move(value);
    node->body = std::move(body);
    return node;
}

Stmt LetStmt::with(const Expr &value, const Stmt &body) const {
    if (value.same_as(this->value) && body.same_as(this->body)) {
        return this;
    }
    return make(name, value, body);
}

Stmt AssertStmt::make(Expr condition, Expr message) {
    internal_assert(condition.defined()) << "AssertStmt of undefined\n";
    internal_assert(message.type() == Int(32)) << "AssertStmt message must be an int:" << message << "\n";

    AssertStmt *node = new AssertStmt;
    node->condition = std::move(condition);
    node->message = std::move(message);
    return node;
}

Stmt AssertStmt::with(const Expr &condition, const Expr &message) const {
    if (condition.same_as(this->condition) && message.same_as(this->message)) {
        return this;
    }
    return make(condition, message);
}

Stmt ProducerConsumer::make(const std::string &name, bool is_producer, Stmt body) {
    internal_assert(body.defined()) << "ProducerConsumer of undefined\n";

    ProducerConsumer *node = new ProducerConsumer;
    node->name = name;
    node->is_producer = is_producer;
    node->body = std::move(body);
    return node;
}

Stmt ProducerConsumer::with(const Stmt &body) const {
    if (body.same_as(this->body)) {
        return this;
    }
    return make(name, is_producer, body);
}

Stmt ProducerConsumer::make_produce(const std::string &name, Stmt body) {
    return ProducerConsumer::make(name, true, std::move(body));
}

Stmt ProducerConsumer::make_consume(const std::string &name, Stmt body) {
    return ProducerConsumer::make(name, false, std::move(body));
}

Stmt For::make(const std::string &name,
               Expr min, Expr max,
               ForType for_type, Partition partition_policy,
               DeviceAPI device_api,
               Stmt body) {
    internal_assert(min.defined()) << "For of undefined\n";
    internal_assert(max.defined()) << "For of undefined\n";
    internal_assert(min.type() == Int(32)) << "For with non-integer min\n";
    internal_assert(max.type() == Int(32)) << "For with non-integer max\n";
    internal_assert(body.defined()) << "For of undefined\n";

    For *node = new For;
    node->name = name;
    node->min = std::move(min);
    node->max = std::move(max);
    node->for_type = for_type;
    node->partition_policy = partition_policy;
    node->device_api = device_api;
    node->body = std::move(body);
    return node;
}

Stmt For::with(const Expr &min, const Expr &max, const Stmt &body) const {
    if (min.same_as(this->min) &&
        max.same_as(this->max) &&
        body.same_as(this->body)) {
        return this;
    }
    return make(name, min, max, for_type, partition_policy,
                device_api, body);
}

Stmt Acquire::make(Expr semaphore, Expr count, Stmt body) {
    internal_assert(semaphore.defined()) << "Acquire with undefined semaphore\n";
    internal_assert(body.defined()) << "Acquire with undefined body\n";

    Acquire *node = new Acquire;
    node->semaphore = std::move(semaphore);
    node->count = std::move(count);
    node->body = std::move(body);
    return node;
}

Stmt Acquire::with(const Expr &semaphore, const Expr &count, const Stmt &body) const {
    if (semaphore.same_as(this->semaphore) &&
        count.same_as(this->count) &&
        body.same_as(this->body)) {
        return this;
    }
    return make(semaphore, count, body);
}

Stmt Store::make(const std::string &name, Expr value, Expr index, Parameter param, Expr predicate, ModulusRemainder alignment, bool is_streaming) {
    internal_assert(predicate.defined()) << "Store with undefined predicate\n";
    internal_assert(value.defined()) << "Store of undefined\n";
    internal_assert(index.defined()) << "Store of undefined\n";
    internal_assert(value.type().lanes() == index.type().lanes()) << "Vector lanes of Store must match vector lanes of index\n";
    internal_assert(value.type().lanes() == predicate.type().lanes())
        << "Vector lanes of Store must match vector lanes of predicate\n";

    Store *node = new Store;
    node->name = name;
    node->predicate = std::move(predicate);
    node->value = std::move(value);
    node->index = std::move(index);
    node->param = std::move(param);
    node->alignment = alignment;
    node->is_streaming = is_streaming;
    return node;
}

Stmt Store::make(const std::string &name, Expr value, Expr index) {
    // Compute the lane count before moving out of value.
    int lanes = value.type().lanes();
    return make(name, std::move(value), std::move(index), Parameter(),
                const_true(lanes), ModulusRemainder(), false);
}

Stmt Store::with(const Expr &value, const Expr &index, const Expr &predicate, ModulusRemainder alignment) const {
    if (value.same_as(this->value) &&
        index.same_as(this->index) &&
        predicate.same_as(this->predicate) &&
        alignment == this->alignment) {
        return this;
    }
    return make(name, value, index, param,
                predicate, alignment, is_streaming);
}

Stmt Provide::make(const std::string &name, const std::vector<Expr> &values, const std::vector<Expr> &args, const Expr &predicate) {
    internal_assert(predicate.defined()) << "Provide with undefined predicate\n";
    internal_assert(!values.empty()) << "Provide of no values\n";
    for (const auto &value : values) {
        internal_assert(value.defined()) << "Provide of undefined value\n";
    }
    for (const auto &arg : args) {
        internal_assert(arg.defined()) << "Provide to undefined location\n";
    }

    Provide *node = new Provide;
    node->name = name;
    node->values = values;
    node->args = args;
    node->predicate = predicate;
    return node;
}

Stmt Provide::with(const std::vector<Expr> &values, const std::vector<Expr> &args,
                   const Expr &predicate) const {
    if (all_same_as(values, this->values) &&
        all_same_as(args, this->args) &&
        predicate.same_as(this->predicate)) {
        return this;
    }
    return make(name, values, args, predicate);
}

Stmt Allocate::make(const std::string &name, Type type, MemoryType memory_type,
                    const std::vector<Expr> &extents,
                    Expr condition, Stmt body,
                    Expr new_expr, const std::string &free_function, int padding) {
    for (const auto &extent : extents) {
        internal_assert(extent.defined()) << "Allocate of undefined extent\n";
        internal_assert(extent.type().is_scalar() == 1) << "Allocate of vector extent\n";
    }
    internal_assert(body.defined()) << "Allocate of undefined\n";
    internal_assert(condition.defined()) << "Allocate with undefined condition\n";
    internal_assert(condition.type().is_bool()) << "Allocate condition is not boolean\n";
    internal_assert(!(new_expr.defined() && padding))
        << "Allocate nodes with custom new expressions may not have padding\n";

    Allocate *node = new Allocate;
    node->name = name;
    node->type = type;
    node->memory_type = memory_type;
    node->extents = extents;
    node->new_expr = std::move(new_expr);
    node->free_function = free_function;
    node->condition = std::move(condition);
    node->padding = padding;
    node->body = std::move(body);
    return node;
}

Stmt Allocate::with(const std::vector<Expr> &extents, const Expr &condition, const Stmt &body,
                    const Expr &new_expr) const {
    if (all_same_as(extents, this->extents) &&
        condition.same_as(this->condition) &&
        body.same_as(this->body) &&
        new_expr.same_as(this->new_expr)) {
        return this;
    }
    return make(name, type, memory_type, extents, condition,
                body, new_expr, free_function, padding);
}

Stmt Allocate::with(const std::vector<Expr> &extents, const Expr &condition, const Stmt &body) const {
    if (all_same_as(extents, this->extents) &&
        condition.same_as(this->condition) &&
        body.same_as(this->body)) {
        return this;
    }
    return make(name, type, memory_type, extents, condition,
                body, new_expr, free_function, padding);
}

int32_t Allocate::constant_allocation_size(const std::vector<Expr> &extents, const std::string &name) {
    int64_t result = 1;

    for (const auto &extent : extents) {
        if (const IntImm *int_size = extent.as<IntImm>()) {
            // Check if the individual dimension is > 2^31 - 1. Not
            // currently necessary because it's an int32_t, which is
            // always smaller than 2^31 - 1. If we ever upgrade the
            // type of IntImm but not the maximum allocation size, we
            // should re-enable this.
            /*
            if ((int64_t)int_size->value > (((int64_t)(1)<<31) - 1)) {
                user_error
                    << "Dimension " << i << " for allocation " << name << " has size " <<
                    int_size->value << " which is greater than 2^31 - 1.";
            }
            */
            result *= int_size->value;
            if (result > (static_cast<int64_t>(1) << 31) - 1) {
                user_error
                    << "Total size for allocation " << name
                    << " is constant but exceeds 2^31 - 1.\n";
            }
        } else {
            return 0;
        }
    }

    return static_cast<int32_t>(result);
}

int32_t Allocate::constant_allocation_size() const {
    return Allocate::constant_allocation_size(extents, name);
}

Stmt Free::make(const std::string &name) {
    Free *node = new Free;
    node->name = name;
    return node;
}

Stmt Realize::make(const std::string &name, const std::vector<Type> &types, MemoryType memory_type, const Region &bounds, Expr condition, Stmt body) {
    for (const auto &bound : bounds) {
        internal_assert(bound.min.defined()) << "Realize of undefined\n";
        internal_assert(bound.extent.defined()) << "Realize of undefined\n";
        internal_assert(bound.min.type().is_scalar()) << "Realize of vector size\n";
        internal_assert(bound.extent.type().is_scalar()) << "Realize of vector size\n";
    }
    internal_assert(body.defined()) << "Realize of undefined\n";
    internal_assert(!types.empty()) << "Realize has empty type\n";
    internal_assert(condition.defined()) << "Realize with undefined condition\n";
    internal_assert(condition.type().is_bool()) << "Realize condition is not boolean\n";

    Realize *node = new Realize;
    node->name = name;
    node->types = types;
    node->memory_type = memory_type;
    node->bounds = bounds;
    node->condition = std::move(condition);
    node->body = std::move(body);
    return node;
}

Stmt Realize::with(const Region &bounds, const Expr &condition, const Stmt &body) const {
    if (all_same_as(bounds, this->bounds) &&
        condition.same_as(this->condition) &&
        body.same_as(this->body)) {
        return this;
    }
    return make(name, types, memory_type, bounds, condition, body);
}

Stmt Prefetch::make(const std::string &name, const std::vector<Type> &types,
                    const Region &bounds,
                    const PrefetchDirective &prefetch,
                    Expr condition, Stmt body) {
    for (const auto &bound : bounds) {
        internal_assert(bound.min.defined()) << "Prefetch of undefined\n";
        internal_assert(bound.extent.defined()) << "Prefetch of undefined\n";
        internal_assert(bound.min.type().is_scalar()) << "Prefetch of vector size\n";
        internal_assert(bound.extent.type().is_scalar()) << "Prefetch of vector size\n";
    }
    internal_assert(!types.empty()) << "Prefetch has empty type\n";
    internal_assert(body.defined()) << "Prefetch of undefined\n";
    internal_assert(condition.defined()) << "Prefetch with undefined condition\n";
    internal_assert(condition.type().is_bool()) << "Prefetch condition is not boolean\n";

    user_assert(is_pure(prefetch.offset)) << "The offset to the prefetch directive must be pure.";

    Prefetch *node = new Prefetch;
    node->name = name;
    node->types = types;
    node->bounds = bounds;
    node->prefetch = prefetch;
    node->condition = std::move(condition);
    node->body = std::move(body);
    return node;
}

Stmt Prefetch::with(const Region &bounds, const Expr &condition, const Stmt &body) const {
    if (all_same_as(bounds, this->bounds) &&
        condition.same_as(this->condition) &&
        body.same_as(this->body)) {
        return this;
    }
    return make(name, types, bounds, prefetch, condition, body);
}

Stmt Block::make(Stmt first, Stmt rest) {
    internal_assert(first.defined()) << "Block of undefined\n";
    internal_assert(rest.defined()) << "Block of undefined\n";

    Block *node = new Block;

    if (const Block *b = first.as<Block>()) {
        // Use a canonical block nesting order
        node->first = b->first;
        node->rest = Block::make(b->rest, std::move(rest));
    } else {
        node->first = std::move(first);
        node->rest = std::move(rest);
    }

    return node;
}

Stmt Block::make(const std::vector<Stmt> &stmts) {
    if (stmts.empty()) {
        return Stmt();
    }
    Stmt result = stmts.back();
    for (size_t i = stmts.size() - 1; i > 0; i--) {
        result = Block::make(stmts[i - 1], result);
    }
    return result;
}

std::vector<Stmt> Block::to_vector(const Stmt &s) {
    std::vector<Stmt> result;
    // Blocks are right-leaning: 'first' is never itself a Block.
    Stmt rest = s;
    while (const Block *b = rest.as<Block>()) {
        result.push_back(b->first);
        rest = b->rest;
    }
    if (rest.defined()) {
        result.push_back(std::move(rest));
    }
    return result;
}

Stmt Block::with(const Stmt &first, const Stmt &rest) const {
    if (first.same_as(this->first) && rest.same_as(this->rest)) {
        return this;
    }
    return make(first, rest);
}

Stmt Fork::make(Stmt first, Stmt rest) {
    internal_assert(first.defined()) << "Fork of undefined\n";
    internal_assert(rest.defined()) << "Fork of undefined\n";

    Fork *node = new Fork;

    if (const Fork *b = first.as<Fork>()) {
        // Use a canonical fork nesting order
        node->first = b->first;
        node->rest = Fork::make(b->rest, std::move(rest));
    } else {
        node->first = std::move(first);
        node->rest = std::move(rest);
    }

    return node;
}

Stmt Fork::with(const Stmt &first, const Stmt &rest) const {
    if (first.same_as(this->first) && rest.same_as(this->rest)) {
        return this;
    }
    return make(first, rest);
}

Stmt IfThenElse::make(Expr condition, Stmt then_case, Stmt else_case) {
    internal_assert(condition.defined() && then_case.defined()) << "IfThenElse of undefined\n";
    // else_case may be null.

    internal_assert(condition.type().is_scalar()) << "IfThenElse with vector condition\n";

    IfThenElse *node = new IfThenElse;
    node->condition = std::move(condition);
    node->then_case = std::move(then_case);
    node->else_case = std::move(else_case);
    return node;
}

Stmt IfThenElse::with(const Expr &condition, const Stmt &then_case, const Stmt &else_case) const {
    if (condition.same_as(this->condition) &&
        then_case.same_as(this->then_case) &&
        else_case.same_as(this->else_case)) {
        return this;
    }
    return make(condition, then_case, else_case);
}

Stmt Evaluate::make(Expr v) {
    internal_assert(v.defined()) << "Evaluate of undefined\n";

    Evaluate *node = new Evaluate;
    node->value = std::move(v);
    return node;
}

Stmt Evaluate::with(const Expr &value) const {
    if (value.same_as(this->value)) {
        return this;
    }
    return make(value);
}

Expr Call::make(const Function &func, const std::vector<Expr> &args, int idx,
                bool follow_global_wrappers) {
    internal_assert(idx >= 0 &&
                    idx < func.outputs())
        << "Value index out of range in call to halide function\n";
    internal_assert(func.has_pure_definition() || func.has_extern_definition())
        << "Call to undefined halide function\n";
    FunctionPtr fp = func.get_contents();
    fp.follow_global_wrappers = follow_global_wrappers;
    return make(func.output_types()[(size_t)idx], func.name(), args, Halide,
                fp, idx, Buffer<>(), Parameter());
}

namespace {

constexpr const char *intrinsic_op_names[] = {
    // keep-sorted start
    "abs",
    "absd",
    "add_image_checks_marker",
    "alloca",
    "bitwise_and",
    "bitwise_not",
    "bitwise_or",
    "bitwise_xor",
    "bool_to_mask",
    "bundle",
    "call_cached_indirect_function",
    "cast_mask",
    "concat_bits",
    "count_leading_zeros",
    "count_trailing_zeros",
    "cuda_await_copies",
    "cuda_bypass_registers",
    "debug_to_file",
    "declare_allocation",
    "declare_box_required_at_production",
    "declare_box_required_at_realization",
    "declare_box_required_at_root",
    "declare_box_required_inwards",
    "declare_box_touched",
    "declare_stage",
    "div_round_to_zero",
    "dynamic_shuffle",
    "extract_bits",
    "extract_mask_element",
    "fixed_to_float",
    "get_runtime_streaming_vscale",
    "get_runtime_vscale",
    "get_user_context",
    "gpu_shuffle_down",
    "gpu_shuffle_idx",
    "gpu_shuffle_up",
    "gpu_shuffle_xor",
    "gpu_thread_barrier",
    "halving_add",
    "halving_sub",
    "hvx_gather",
    "hvx_scatter",
    "hvx_scatter_acc",
    "hvx_scatter_release",
    "if_then_else",
    "if_then_else_mask",
    "image_load",
    "image_store",
    "lerp",
    "likely",
    "likely_if_innermost",
    "load_typed_struct_member",
    "make_struct",
    "memoize_expr",
    "mod_round_to_zero",
    "mul_shift_right",
    "mux",
    "offset_pointer",
    "popcount",
    "prefetch",
    "profiling_enable_instance_marker",
    "promise_clamped",
    "random",
    "register_destructor",
    "require",
    "require_mask",
    "return_second",
    "round",
    "round_half_away",
    "rounding_halving_add",
    "rounding_mul_shift_right",
    "rounding_shift_left",
    "rounding_shift_right",
    "saturating_add",
    "saturating_cast",
    "saturating_sub",
    "scatter_gather",
    "select_mask",
    "shift_left",
    "shift_right",
    "signed_integer_overflow",
    "size_of_halide_buffer_t",
    "skip_stages_marker",
    "sliding_window_marker",
    "sorted_avg",
    "specialization_branch_marker",
    "stream_store_fence",
    "strict_add",
    "strict_cast",
    "strict_div",
    "strict_eq",
    "strict_fma",
    "strict_le",
    "strict_lt",
    "strict_max",
    "strict_min",
    "strict_mul",
    "strict_sub",
    "stringify",
    "struct_field_read",
    "struct_pack",
    "target_arch_is",
    "target_bits",
    "target_has_feature",
    "target_natural_vector_size",
    "target_os_is",
    "trace_bounds_required_marker",
    "undef",
    "unreachable",
    "unsafe_promise_clamped",
    "widen_right_add",
    "widen_right_mul",
    "widen_right_sub",
    "widening_add",
    "widening_mul",
    "widening_shift_left",
    "widening_shift_right",
    "widening_sub",
    "wmma_fragment_to_matrix_d",
    "wmma_lane_owns",
    "wmma_matrix_to_fragment_a",
    "wmma_matrix_to_fragment_b",
    "wmma_matrix_to_fragment_c",
    "wmma_mma",
    // keep-sorted end
};

static_assert(std::size(intrinsic_op_names) == Call::IntrinsicOpCount,
              "intrinsic_op_names needs attention");

constexpr bool intrinsic_op_names_sorted() {
    for (size_t i = 1; i < std::size(intrinsic_op_names); i++) {
        if (std::string_view(intrinsic_op_names[i - 1]) >= std::string_view(intrinsic_op_names[i])) {
            return false;
        }
    }
    return true;
}

static_assert(intrinsic_op_names_sorted(),
              "intrinsic_op_names must be sorted in strictly ascending order");

std::optional<Call::IntrinsicOp> lookup_intrinsic_op(std::string_view name) {
    const auto *begin = std::begin(intrinsic_op_names);
    const auto *end = std::end(intrinsic_op_names);
    const auto *it = std::lower_bound(begin, end, name,
                                      [](const char *a, std::string_view b) {
                                          return std::string_view(a) < b;
                                      });
    if (it != end && std::string_view(*it) == name) {
        return static_cast<Call::IntrinsicOp>(it - begin);
    }
    return std::nullopt;
}

}  // namespace

const char *Call::get_intrinsic_name(IntrinsicOp op) {
    return intrinsic_op_names[op];
}

bool Call::is_lanewise() const {
    for (const Expr &a : args) {
        if (a.type().is_vector() && a.type().lanes() != type.lanes()) {
            return false;
        }
    }

    switch (call_type) {
    case Image:
    case Halide:
    case Extern:
    case ExternCPlusPlus:
        return true;
    case PureExtern:
        // HexagonOptimize emits cross-lane HVX ops (interleave, deinterleave,
        // pack, unpack, add_*mpy, etc.) as PureExtern calls under the
        // "halide.hexagon." namespace.
        if (starts_with(name, "halide.hexagon.")) {
            return type.is_scalar();
        }
        return true;
    case Intrinsic:
    case PureIntrinsic:
        break;
    }

    if (intrinsic_op == IntrinsicOpCount) {
        // Unregistered string-named vector intrinsics (e.g. AMX "tile_*" or
        // LoopCarry's ad-hoc bundles) are conservatively not lanewise; scalar
        // calls with scalar args (checked above) are vacuously lanewise.
        return type.is_scalar();
    }

    switch (intrinsic_op) {
    // Cross-lane or whole-vector intrinsics:
    case bundle:
    case cuda_bypass_registers:
    case dynamic_shuffle:
    case extract_mask_element:
    case gpu_shuffle_down:
    case gpu_shuffle_idx:
    case gpu_shuffle_up:
    case gpu_shuffle_xor:
    case hvx_gather:
    case hvx_scatter:
    case hvx_scatter_acc:
    case hvx_scatter_release:
    case scatter_gather:
    case wmma_fragment_to_matrix_d:
    case wmma_lane_owns:
    case wmma_matrix_to_fragment_a:
    case wmma_matrix_to_fragment_b:
    case wmma_matrix_to_fragment_c:
    case wmma_mma:
        return false;

    // Lane-parallel intrinsics (including inherently-scalar intrinsics, which
    // satisfy the per-lane property vacuously on their single lane, and
    // make_struct, whose scalar-with-vector-args case is rejected above):
    case abs:
    case absd:
    case add_image_checks_marker:
    case alloca:
    case bitwise_and:
    case bitwise_not:
    case bitwise_or:
    case bitwise_xor:
    case bool_to_mask:
    case call_cached_indirect_function:
    case cast_mask:
    case concat_bits:
    case count_leading_zeros:
    case count_trailing_zeros:
    case cuda_await_copies:
    case debug_to_file:
    case declare_allocation:
    case declare_box_required_at_production:
    case declare_box_required_at_realization:
    case declare_box_required_at_root:
    case declare_box_required_inwards:
    case declare_box_touched:
    case declare_stage:
    case div_round_to_zero:
    case extract_bits:
    case fixed_to_float:
    case get_runtime_streaming_vscale:
    case get_runtime_vscale:
    case get_user_context:
    case gpu_thread_barrier:
    case halving_add:
    case halving_sub:
    case if_then_else:
    case if_then_else_mask:
    case image_load:
    case image_store:
    case lerp:
    case likely:
    case likely_if_innermost:
    case load_typed_struct_member:
    case make_struct:
    case memoize_expr:
    case mod_round_to_zero:
    case mul_shift_right:
    case mux:
    case offset_pointer:
    case popcount:
    case prefetch:
    case profiling_enable_instance_marker:
    case promise_clamped:
    case random:
    case register_destructor:
    case require:
    case require_mask:
    case return_second:
    case round:
    case round_half_away:
    case rounding_halving_add:
    case rounding_mul_shift_right:
    case rounding_shift_left:
    case rounding_shift_right:
    case saturating_add:
    case saturating_cast:
    case saturating_sub:
    case select_mask:
    case shift_left:
    case shift_right:
    case signed_integer_overflow:
    case size_of_halide_buffer_t:
    case skip_stages_marker:
    case sliding_window_marker:
    case sorted_avg:
    case specialization_branch_marker:
    case stream_store_fence:
    case strict_add:
    case strict_cast:
    case strict_div:
    case strict_eq:
    case strict_fma:
    case strict_le:
    case strict_lt:
    case strict_max:
    case strict_min:
    case strict_mul:
    case strict_sub:
    case stringify:
    case struct_field_read:
    case struct_pack:
    case target_arch_is:
    case target_bits:
    case target_has_feature:
    case target_natural_vector_size:
    case target_os_is:
    case trace_bounds_required_marker:
    case undef:
    case unreachable:
    case unsafe_promise_clamped:
    case widen_right_add:
    case widen_right_mul:
    case widen_right_sub:
    case widening_add:
    case widening_mul:
    case widening_shift_left:
    case widening_shift_right:
    case widening_sub:
        return true;

    case IntrinsicOpCount:
        internal_error << "Invalid IntrinsicOp\n";
    }
    return false;
}

namespace {

Expr make_call_impl(Type type, const std::string &name, Call::IntrinsicOp intrinsic_op,
                    const std::vector<Expr> &args, Call::CallType call_type,
                    FunctionPtr func, int value_index,
                    Buffer<> image, Parameter param) {
    if (intrinsic_op == Call::prefetch && call_type == Call::Intrinsic) {
        internal_assert(args.size() % 2 == 0)
            << "Number of args to a prefetch call should be even: {base, offset, extent0, stride0, extent1, stride1, ...}\n";
    }
    for (size_t i = 0; i < args.size(); i++) {
        internal_assert(args[i].defined()) << "Call of " << name << " with argument " << i << " undefined.\n";
    }
    if (call_type == Call::Halide) {
        for (const auto &arg : args) {
            internal_assert(arg.type() == Int(32))
                << "Args to call to halide function must be type Int(32)\n";
        }
    } else if (call_type == Call::Image) {
        internal_assert((param.defined() || image.defined()))
            << "Call node to undefined image\n";
        for (const auto &arg : args) {
            internal_assert(arg.type() == Int(32))
                << "Args to load from image must be type Int(32)\n";
        }
    }

    Call *node = new Call;
    node->type = type;
    node->name = name;
    uint32_t h = combine_hash((uint32_t)std::hash<std::string>{}(name),
                              (uint32_t)call_type, (uint32_t)value_index);
    for (const auto &arg : args) {
        h = combine_hash(h, arg.hash());
    }
    node->set_hash(h);
    node->args = args;
    node->call_type = call_type;
    node->func = std::move(func);
    node->value_index = value_index;
    node->intrinsic_op = intrinsic_op;
    node->image = std::move(image);
    node->param = std::move(param);
    return node;
}

}  // namespace

Expr Call::make(Type type, Call::IntrinsicOp op, const std::vector<Expr> &args, CallType call_type,
                FunctionPtr func, int value_index,
                const Buffer<> &image, Parameter param) {
    internal_assert(call_type == Call::Intrinsic || call_type == Call::PureIntrinsic);
    return make_call_impl(type, intrinsic_op_names[op], op, args, call_type,
                          std::move(func), value_index, image, std::move(param));
}

Expr Call::make(Type type, const std::string &name, const std::vector<Expr> &args, CallType call_type,
                FunctionPtr func, int value_index,
                Buffer<> image, Parameter param) {
    const IntrinsicOp op = (call_type == Call::Intrinsic || call_type == Call::PureIntrinsic) ?
                               lookup_intrinsic_op(name).value_or(Call::IntrinsicOpCount) :
                               Call::IntrinsicOpCount;
    return make_call_impl(type, name, op, args, call_type,
                          std::move(func), value_index, std::move(image), std::move(param));
}

Expr Call::with(const std::vector<Expr> &args) const {
    if (all_same_as(args, this->args)) {
        return this;
    }
    return make_call_impl(type, name, intrinsic_op, args, call_type, func, value_index, image, param);
}

Expr Variable::make(Type type, const std::string &name, Buffer<> image, Parameter param, ReductionDomain reduction_domain) {
    internal_assert(!name.empty());
    Variable *node = new Variable;
    node->type = type;
    node->name = name;
    node->set_hash((uint32_t)std::hash<std::string>{}(name));
    node->image = std::move(image);
    node->param = std::move(param);
    node->reduction_domain = std::move(reduction_domain);
    return node;
}

Expr Shuffle::make(const std::vector<Expr> &vectors,
                   const std::vector<int> &indices) {
    internal_assert(!vectors.empty()) << "Shuffle of zero vectors.\n";
    internal_assert(!indices.empty()) << "Shuffle with zero indices.\n";
    Type element_ty = vectors.front().type().element_of();
    int input_lanes = 0;
    for (const Expr &i : vectors) {
        internal_assert(i.type().element_of() == element_ty) << "Shuffle of vectors of mismatched types.\n";
        input_lanes += i.type().lanes();
    }
    for (int i : indices) {
        internal_assert(0 <= i && i < input_lanes) << "Shuffle vector index out of range: " << i << "\n";
    }

    Shuffle *node = new Shuffle;
    node->type = element_ty.with_lanes((int)indices.size());
    uint32_t h = 0;
    for (int i : indices) {
        h = combine_hash(h, (uint32_t)i);
    }
    for (const auto &v : vectors) {
        h = combine_hash(h, v.hash());
    }
    node->set_hash(h);
    node->vectors = vectors;
    node->indices = indices;
    return node;
}

Expr Shuffle::make_interleave(const std::vector<Expr> &vectors) {
    internal_assert(!vectors.empty()) << "Interleave of zero vectors.\n";

    if (vectors.size() == 1) {
        return vectors.front();
    }

    int lanes = vectors.front().type().lanes();

    for (const Expr &i : vectors) {
        internal_assert(i.type().lanes() == lanes)
            << "Interleave of vectors with different sizes.\n";
    }

    std::vector<int> indices;
    for (int i = 0; i < lanes; i++) {
        for (int j = 0; j < (int)vectors.size(); j++) {
            indices.push_back(j * lanes + i);
        }
    }

    return make(vectors, indices);
}

Expr Shuffle::make_transpose(Expr e, int cols) {
    internal_assert(e.type().lanes() % cols == 0)
        << "Transpose cols must divide the number of lanes.\n";
    int rows = e.type().lanes() / cols;

    std::vector<int> indices(e.type().lanes());
    for (int j = 0; j < cols; j++) {
        for (int i = 0; i < rows; i++) {
            indices[j * rows + i] = i * cols + j;
        }
    }

    return make({std::move(e)}, indices);
}

Expr Shuffle::make_concat(const std::vector<Expr> &vectors) {
    internal_assert(!vectors.empty()) << "Concat of zero vectors.\n";

    if (vectors.size() == 1) {
        return vectors.front();
    }

    std::vector<int> indices;
    int lane = 0;
    for (const auto &vector : vectors) {
        for (int j = 0; j < vector.type().lanes(); j++) {
            indices.push_back(lane++);
        }
    }

    return make(vectors, indices);
}

Expr Shuffle::make_broadcast(Expr vector, int factor) {
    internal_assert(factor > 0) << "Repeat factor must be positive.\n";
    if (factor == 1) {
        return vector;
    }
    const int lanes = vector.type().lanes();
    std::vector<int> indices(factor * lanes);
    for (size_t i = 0; i < indices.size(); i++) {
        indices[i] = (int)i % lanes;
    }
    return make({std::move(vector)}, indices);
}

Expr Shuffle::make_repeat_each_lane(Expr vector, int factor) {
    internal_assert(factor > 0) << "Repeat factor must be positive.\n";
    if (factor == 1) {
        return vector;
    }
    std::vector<int> indices(factor * vector.type().lanes());
    for (size_t i = 0; i < indices.size(); i++) {
        indices[i] = (int)i / factor;
    }
    return make({std::move(vector)}, indices);
}

Expr Shuffle::make_slice(Expr vector, int begin, int stride, int size) {
    if (begin == 0 && size == vector.type().lanes() && stride == 1) {
        return vector;
    }

    std::vector<int> indices;
    indices.reserve(size);
    for (int i = 0; i < size; i++) {
        indices.push_back(begin + i * stride);
    }

    return make({std::move(vector)}, indices);
}

Expr Shuffle::make_extract_element(Expr vector, int i) {
    return make_slice(std::move(vector), i, 1, 1);
}

std::optional<int> Shuffle::is_broadcast() const {
    if (vectors.size() != 1) {
        return std::nullopt;
    }
    const int src_lanes = vectors[0].type().lanes();
    const int lanes = (int)indices.size();
    if (src_lanes < 2 || lanes % src_lanes != 0 || lanes / src_lanes < 2) {
        return std::nullopt;
    }
    for (int i = 0; i < lanes; i++) {
        if (indices[i] != i % src_lanes) {
            return std::nullopt;
        }
    }
    return lanes / src_lanes;
}

std::optional<int> Shuffle::is_repeat_each_lane() const {
    if (vectors.size() != 1) {
        return std::nullopt;
    }
    const int src_lanes = vectors[0].type().lanes();
    const int lanes = (int)indices.size();
    if (src_lanes < 2 || lanes % src_lanes != 0 || lanes / src_lanes < 2) {
        return std::nullopt;
    }
    const int factor = lanes / src_lanes;
    for (int i = 0; i < lanes; i++) {
        if (indices[i] != i / factor) {
            return std::nullopt;
        }
    }
    return factor;
}

bool Shuffle::is_interleave() const {
    int lanes = vectors.front().type().lanes();

    // Don't consider concat of scalars as an interleave.
    if (lanes == 1) {
        return false;
    }

    for (const Expr &i : vectors) {
        if (i.type().lanes() != lanes) {
            return false;
        }
    }

    // Require that we are a complete interleaving.
    if (lanes * vectors.size() != indices.size()) {
        return false;
    }

    for (int i = 0; i < (int)vectors.size(); i++) {
        for (int j = 0; j < lanes; j++) {
            if (indices[j * (int)vectors.size() + i] != i * lanes + j) {
                return false;
            }
        }
    }

    return true;
}

std::vector<std::pair<int, int>> Shuffle::vector_and_lane_indices() const {

    // Construct the mapping for each shuffled element and find the index
    // of which vector to use and the index for which of its lanes to use
    std::vector<std::pair<int, int>> all_indices;
    all_indices.reserve(indices.size());
    for (int i = 0; i < (int)vectors.size(); i++) {
        for (int j = 0; j < vectors[i].type().lanes(); j++) {
            all_indices.emplace_back(i, j);
        }
    }
    std::vector<std::pair<int, int>> result;
    result.reserve(indices.size());
    for (int i : indices) {
        result.push_back(all_indices[i]);
    }
    return result;
}

Stmt Atomic::make(const std::string &producer_name,
                  const std::string &mutex_name,
                  Stmt body) {
    Atomic *node = new Atomic;
    node->producer_name = producer_name;
    node->mutex_name = mutex_name;
    internal_assert(body.defined()) << "Atomic must have a body statement.\n";
    node->body = std::move(body);
    return node;
}

Stmt StreamingStore::make(const std::string &producer_name,
                          Stmt body) {
    internal_assert(body.defined()) << "StreamingStore must have a body statement.\n";
    StreamingStore *node = new StreamingStore;
    node->producer_name = producer_name;
    node->body = std::move(body);
    return node;
}

Stmt StreamingLoads::make(std::optional<std::vector<std::string>> names,
                          Stmt body) {
    internal_assert(body.defined()) << "StreamingLoads must have a body statement.\n";
    StreamingLoads *node = new StreamingLoads;
    node->names = std::move(names);
    node->body = std::move(body);
    return node;
}

Stmt HoistedStorage::make(const std::string &name,
                          Stmt body) {
    internal_assert(body.defined()) << "HoistedStorage must have a body statement.\n";
    HoistedStorage *node = new HoistedStorage;
    node->name = name;
    node->body = std::move(body);
    return node;
}

Stmt Atomic::with(const Stmt &body) const {
    if (body.same_as(this->body)) {
        return this;
    }
    return make(producer_name, mutex_name, body);
}

Stmt HoistedStorage::with(const Stmt &body) const {
    if (body.same_as(this->body)) {
        return this;
    }
    return make(name, body);
}

Expr VectorReduce::make(VectorReduce::Operator op,
                        Expr vec,
                        int lanes) {
    if (vec.type().is_bool()) {
        internal_assert(op == VectorReduce::And || op == VectorReduce::Or)
            << "The only legal operators for VectorReduce on a Bool"
            << "vector are VectorReduce::And and VectorReduce::Or\n";
    }
    internal_assert(!vec.type().is_handle()) << "VectorReduce of handle type";
    // Check the output lanes is a factor of the input lanes. They can
    // also both be zero if we're constructing a wildcard expression.
    internal_assert((lanes == 0 && vec.type().lanes() == 0) ||
                    (lanes != 0 && (vec.type().lanes() % lanes == 0)))
        << "Vector reduce output lanes must be a divisor of the number of lanes in the argument "
        << lanes << " " << vec.type().lanes() << "\n";
    VectorReduce *node = new VectorReduce;
    node->type = vec.type().with_lanes(lanes);
    node->set_hash(combine_hash((uint32_t)op, vec.hash()));
    node->op = op;
    node->value = std::move(vec);
    return node;
}

namespace {

// Helper function to determine if a sequence of indices is a
// contiguous ramp.
bool is_ramp(const std::vector<int> &indices, int stride = 1) {
    for (size_t i = 0; i + 1 < indices.size(); i++) {
        if (indices[i + 1] != indices[i] + stride) {
            return false;
        }
    }
    return true;
}

}  // namespace

bool Shuffle::is_concat() const {
    size_t input_lanes = 0;
    for (const Expr &i : vectors) {
        input_lanes += i.type().lanes();
    }

    // A concat is a ramp where the output has the same number of
    // lanes as the input.
    return indices.size() == input_lanes && is_ramp(indices);
}

std::optional<int> Shuffle::is_transpose() const {
    if (vectors.size() > 1 ||
        (int)indices.size() != vectors[0].type().lanes() ||
        indices.size() < 2 ||
        indices[0] != 0 ||
        indices[1] <= 0) {
        return std::nullopt;
    }
    int cols = indices[1];
    int rows = vectors[0].type().lanes() / cols;
    if ((int)indices.size() != rows * cols) {
        return std::nullopt;
    }
    for (int row = 0; row < rows; row++) {
        for (int col = 0; col < cols; col++) {
            if (indices[col * rows + row] != row * cols + col) {
                return std::nullopt;
            }
        }
    }
    return cols;
}

std::optional<Shuffle::Slice> Shuffle::is_slice() const {
    size_t input_lanes = 0;
    for (const Expr &i : vectors) {
        input_lanes += i.type().lanes();
    }

    // A slice is a ramp where the output does not contain all of the
    // lanes of the input.
    const int stride = indices.size() >= 2 ? indices[1] - indices[0] : 1;
    if (indices.size() < input_lanes && is_ramp(indices, stride)) {
        return Slice{indices[0], stride};
    }
    return std::nullopt;
}

bool Shuffle::is_extract_element() const {
    return indices.size() == 1;
}

template<>
void destroy<IRNode>(const IRNode *t) {
    switch (t->node_type) {
#define HALIDE_DELETE_NODE(T) \
    case IRNodeType::T:       \
        delete (const T *)t;  \
        break;
        HALIDE_FOR_EACH_IR_NODE(HALIDE_DELETE_NODE)
#undef HALIDE_DELETE_NODE
    default:
        unknown_node_type_error(t->node_type);
    }
}

Call::ConstString Call::buffer_get_dimensions = "_halide_buffer_get_dimensions";
Call::ConstString Call::buffer_get_min = "_halide_buffer_get_min";
Call::ConstString Call::buffer_get_extent = "_halide_buffer_get_extent";
Call::ConstString Call::buffer_get_stride = "_halide_buffer_get_stride";
Call::ConstString Call::buffer_get_max = "_halide_buffer_get_max";
Call::ConstString Call::buffer_get_host = "_halide_buffer_get_host";
Call::ConstString Call::buffer_get_device = "_halide_buffer_get_device";
Call::ConstString Call::buffer_get_device_interface = "_halide_buffer_get_device_interface";
Call::ConstString Call::buffer_get_shape = "_halide_buffer_get_shape";
Call::ConstString Call::buffer_get_host_dirty = "_halide_buffer_get_host_dirty";
Call::ConstString Call::buffer_get_device_dirty = "_halide_buffer_get_device_dirty";
Call::ConstString Call::buffer_get_type = "_halide_buffer_get_type";
Call::ConstString Call::buffer_set_host_dirty = "_halide_buffer_set_host_dirty";
Call::ConstString Call::buffer_set_device_dirty = "_halide_buffer_set_device_dirty";
Call::ConstString Call::buffer_is_bounds_query = "_halide_buffer_is_bounds_query";
Call::ConstString Call::buffer_init = "_halide_buffer_init";
Call::ConstString Call::buffer_init_from_buffer = "_halide_buffer_init_from_buffer";
Call::ConstString Call::buffer_crop = "_halide_buffer_crop";
Call::ConstString Call::buffer_set_bounds = "_halide_buffer_set_bounds";
Call::ConstString Call::trace = "halide_trace_helper";

}  // namespace Internal
}  // namespace Halide
