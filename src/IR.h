#ifndef HALIDE_IR_H
#define HALIDE_IR_H

/** \file
 * Subtypes for Halide expressions (\ref Halide::Expr) and statements (\ref Halide::Internal::Stmt)
 */

#include <optional>
#include <string>
#include <vector>

#include "Buffer.h"
#include "Expr.h"
#include "FunctionPtr.h"
#include "LoopPartitioningDirective.h"
#include "ModulusRemainder.h"
#include "Parameter.h"
#include "PrefetchDirective.h"
#include "Reduction.h"
#include "Type.h"
#include "Util.h"

namespace Halide {
namespace Internal {

class Function;

/** The actual IR nodes begin here. Remember that all the Expr nodes
 * also have a public "type" property. */

/** General notes on the semantics of Halide IR nodes:
 *
 * Signed integer types with at least 32 bits are treated as if
 * overflow is impossible: the simplifier is free to apply
 * unbounded-integer identities to them. Halide does not detect
 * overflow at runtime, and the behavior on overflow is left
 * unspecified. We call these (and floats) "no-overflow types". Signed
 * integers with fewer than 32 bits, and unsigned integers of any
 * width, are defined to wrap on overflow. We call these "overflow
 * types".
 *
 * On vectors, all operations operate lane-wise, except for those that
 * explicitly state otherwise (Ramp, Broadcast, Reinterpret, Shuffle,
 * and VectorReduce). Most Call nodes operate lane-wise, with the
 * exception of whole-vector and cross-lane intrinsics; see
 * Call::is_lanewise().
 *
 * Most IR nodes with child Exprs may evaluate those children in any
 * order, re-evaluate them, or eliminate them entirely. The Expr a - a
 * is treated as equivalent to zero, no matter what's hiding in a, and a
 * + b is treated as the same as b + a. I.e. there are no sequence
 * points between children, and while the children may have side-effects
 * (e.g. a Load may fault), it is permissible for simplification to
 * remove or duplicate these side effects. So be very careful with Call
 * nodes with side-effects - if you multiply them by zero they may never
 * happen. The exception is the Evaluate Stmt, which is guaranteed to
 * evaluate its child Expr once, and of course the Store Stmt (when the
 * predicate is true), which has a visible effect on memory. Control
 * flow Stmts (in particular Block and For) provide sequencing, and
 * IfThenElse must be used for conditional evaluation. AssertStmts also
 * provide sequencing and conditional evaluation.
 *
 * Floating point operations use fast-math rules. They are assumed to
 * never be NaN or Inf, and they are assumed to uphold the same
 * identities as real numbers. So in the paragraph above, a - a really
 * is treated as zero, even if a is Inf. If this is a problem, use the
 * strict float intrinsics.
 */

/** Cast a node from one type to another. Can't change vector widths. If
 * the destination type can't represent the value, the semantics are as
 * follows:
 *
 * - Float to Int/UInt casts truncate towards zero.
 * - Casts to no-overflow types (i.e. Int(32) and Int(64)) are assumed
 *   to never overflow.
 * - Float casts to other Int/UInt types saturate.
 * - Casts to overflow types wrap.
 *
 * FIXME: The simplifier saturates overflowing float to int/uint casts, but the backends do not.
 */
struct Cast : public ExprNode<Cast> {
    Expr value;

    static Expr make(Type t, Expr v);

    static const IRNodeType _node_type = IRNodeType::Cast;

    /** Check if the cast is equivalent to a reinterpret. */
    bool is_reinterpret() const {
        return (type.is_int_or_uint() &&
                value.type().is_int_or_uint() &&
                type.bits() == value.type().bits());
    }
};

/** Reinterpret value as another type, without affecting any of the bits
 * (on little-endian systems). May change the number of vector lanes as
 * long as the total number of bits of the entire vector is
 * preserved. */
struct Reinterpret : public ExprNode<Reinterpret> {
    Expr value;

    static Expr make(Type t, Expr v);

    static const IRNodeType _node_type = IRNodeType::Reinterpret;
};

/** The sum of two expressions. Overflow is assumed impossible for no-overflow
 * types, and wraps for overflow types. */
struct Add : public ExprNode<Add> {
    Expr a, b;

    static Expr make(Expr a, Expr b);

    static const IRNodeType _node_type = IRNodeType::Add;
};

/** The difference of two expressions. Same overflow semantics as Add. */
struct Sub : public ExprNode<Sub> {
    Expr a, b;

    static Expr make(Expr a, Expr b);

    static const IRNodeType _node_type = IRNodeType::Sub;
};

/** The product of two expressions. Same overflow semantics as Add. */
struct Mul : public ExprNode<Mul> {
    Expr a, b;

    static Expr make(Expr a, Expr b);

    static const IRNodeType _node_type = IRNodeType::Mul;
};

/** The ratio of two expressions. For integers, rounds according to the
 * sign of the denominator - down for positive denominators, and up for
 * negative denominators. This is known as Euclidean division. Note
 * that this is unlike C. For integers, division by zero evaluates to
 * zero. For floats, division by zero is undefined - use the strict_div
 * intrinsic if you need IEEE NaN/Inf behavior. For overflow types,
 * dividing the most negative representable value by -1 wraps,
 * returning that same most negative value. */
struct Div : public ExprNode<Div> {
    Expr a, b;

    static Expr make(Expr a, Expr b);

    static const IRNodeType _node_type = IRNodeType::Div;
};

/** The remainder of a / b. For integers, the result is never negative,
 * and division by zero evaluates to zero. For non-zero b, the Euclidean
 * identity is upheld: (a/b)*b + (a%b) == a. For floats, this is defined
 * using floor division: a%b = a - floor(a/b)*b. Note that this may be
 * negative.
 *
 * FIXME: Bounds inference treats float mod as always positive. */
struct Mod : public ExprNode<Mod> {
    Expr a, b;

    static Expr make(Expr a, Expr b);

    static const IRNodeType _node_type = IRNodeType::Mod;
};

/** The lesser of two values */
struct Min : public ExprNode<Min> {
    Expr a, b;

    static Expr make(Expr a, Expr b);

    static const IRNodeType _node_type = IRNodeType::Min;
};

/** The greater of two values */
struct Max : public ExprNode<Max> {
    Expr a, b;

    static Expr make(Expr a, Expr b);

    static const IRNodeType _node_type = IRNodeType::Max;
};

/** Whether the first expression is equal to the second */
struct EQ : public ExprNode<EQ> {
    Expr a, b;

    static Expr make(Expr a, Expr b);

    static const IRNodeType _node_type = IRNodeType::EQ;
};

/** Whether the first expression is not equal to the second */
struct NE : public ExprNode<NE> {
    Expr a, b;

    static Expr make(Expr a, Expr b);

    static const IRNodeType _node_type = IRNodeType::NE;
};

/** Whether the first expression less than the second */
struct LT : public ExprNode<LT> {
    Expr a, b;

    static Expr make(Expr a, Expr b);

    static const IRNodeType _node_type = IRNodeType::LT;
};

/** Whether the first expression less than or equal to the second */
struct LE : public ExprNode<LE> {
    Expr a, b;

    static Expr make(Expr a, Expr b);

    static const IRNodeType _node_type = IRNodeType::LE;
};

/** Whether the first expression greater than the second. Note that this gets
 * normalized to LT by the simplifier. */
struct GT : public ExprNode<GT> {
    Expr a, b;

    static Expr make(Expr a, Expr b);

    static const IRNodeType _node_type = IRNodeType::GT;
};

/** Whether the first expression greater than or equal to the second. Like GT,
 * this gets normalized to LE by the simplifier. */
struct GE : public ExprNode<GE> {
    Expr a, b;

    static Expr make(Expr a, Expr b);

    static const IRNodeType _node_type = IRNodeType::GE;
};

/** Logical and - are both expressions true */
struct And : public ExprNode<And> {
    Expr a, b;

    static Expr make(Expr a, Expr b);

    static const IRNodeType _node_type = IRNodeType::And;
};

/** Logical or - is at least one of the expressions true */
struct Or : public ExprNode<Or> {
    Expr a, b;

    static Expr make(Expr a, Expr b);

    static const IRNodeType _node_type = IRNodeType::Or;
};

/** Logical not - true if the expression false */
struct Not : public ExprNode<Not> {
    Expr a;

    static Expr make(Expr a);

    static const IRNodeType _node_type = IRNodeType::Not;
};

/** A ternary operator. Evaluates 'true_value' and 'false_value', then
 * selects between them based on 'condition'. Unlike the ternary
 * operator in C, always evaluates both sides. Acts independently per
 * vector lane, so the condition must have the same number of lanes as
 * the true and false values. */
struct Select : public ExprNode<Select> {
    Expr condition, true_value, false_value;

    static Expr make(Expr condition, Expr true_value, Expr false_value);

    static const IRNodeType _node_type = IRNodeType::Select;
};

/** Load a value from a named symbol if predicate is true. The buffer is
 * treated as an array of the 'type' of this Load node. That is, the
 * buffer has no inherent type. The name may be the name of an enclosing
 * allocation, an input or output buffer, or any other symbol of type
 * Handle(). A load from one name is assumed to never alias a store to a
 * different name, and may be reordered with respect to such stores. */
struct Load : public ExprNode<Load> {
    std::string name;

    Expr predicate, index;

    // If it's a load from an image argument or compiled-in constant
    // image, this will point to that
    Buffer<> image;

    // If it's a load from an image parameter, this points to that
    Parameter param;

    // The alignment of the index. If the index is a vector, this is
    // the alignment of the first lane.
    ModulusRemainder alignment;

    // Whether this access should bypass the cache when supported by the target.
    bool is_streaming;

    static Expr make(Type type, const std::string &name,
                     Expr index, Buffer<> image,
                     Parameter param,
                     Expr predicate,
                     ModulusRemainder alignment,
                     bool is_streaming);

    /** Make an unpredicated, non-streaming Load from an internal buffer, with
     * no image or parameter and no known alignment. */
    static Expr make(Type type, const std::string &name, Expr index);

    /** Make a Load that loads from the same buffer as this one, but with new
     * children. The type is the element type of this Load, with the lane count
     * taken from the new index. Returns this Load unchanged if the new children
     * are the same as the existing ones. */
    Expr with(const Expr &index, const Expr &predicate, ModulusRemainder alignment) const;

    static const IRNodeType _node_type = IRNodeType::Load;
};

/** A linear ramp vector node. This is vector with 'lanes' elements,
 * where element i is 'base' + i*'stride'. This is a convenient way to
 * pass around vectors without busting them up into individual
 * elements. E.g. a dense vector load from a buffer can use a ramp node
 * with stride 1 as the index. The base and stride can also be vectors,
 * in which case ramp(b, s, l) is the concatenation of the vectors [b, b
 * + s, b + 2 * s ... ]**/
struct Ramp : public ExprNode<Ramp> {
    Expr base, stride;
    int lanes;

    static Expr make(Expr base, Expr stride, int lanes);

    static const IRNodeType _node_type = IRNodeType::Ramp;
};

/** A vector with 'lanes' elements, in which every element is
 * 'value'. This is a special case of the ramp node above, in which the
 * stride is zero. If the value is a vector, this is the concatenation
 * of 'lanes' repeated copies of that vector. */
struct Broadcast : public ExprNode<Broadcast> {
    Expr value;
    int lanes;

    static Expr make(Expr value, int lanes);

    static const IRNodeType _node_type = IRNodeType::Broadcast;
};

/** A let expression, like you might find in a functional
 * language. Within the expression \ref Let::body, instances of the Var
 * node \ref Let::name refer to \ref Let::value. */
struct Let : public ExprNode<Let> {
    std::string name;
    Expr value, body;

    static Expr make(const std::string &name, Expr value, Expr body);

    /** Make a Let with the same name as this one, but with new children.
     * Returns this Let unchanged if the new children are the same as the
     * existing ones. */
    Expr with(const Expr &value, const Expr &body) const;

    static const IRNodeType _node_type = IRNodeType::Let;
};

/** The statement form of a let node. Within the statement 'body',
 * instances of the Var named 'name' refer to 'value' */
struct LetStmt : public StmtNode<LetStmt> {
    std::string name;
    Expr value;
    Stmt body;

    static Stmt make(const std::string &name, Expr value, Stmt body);

    /** Make a LetStmt with the same name as this one, but with new children.
     * Returns this LetStmt unchanged if the new children are the same as the
     * existing ones. */
    Stmt with(const Expr &value, const Stmt &body) const;

    static const IRNodeType _node_type = IRNodeType::LetStmt;
};

/** If the 'condition' is false, then evaluate and return the message, which
 * should be a call to an error function. The two child Exprs are evaluated in
 * order, and the second is only evaluated if the first was false. */
struct AssertStmt : public StmtNode<AssertStmt> {
    // if condition then val else error out with message
    Expr condition;
    Expr message;

    static Stmt make(Expr condition, Expr message);

    /** Make an AssertStmt with new children. Returns this AssertStmt unchanged
     * if the new children are the same as the existing ones. */
    Stmt with(const Expr &condition, const Expr &message) const;

    static const IRNodeType _node_type = IRNodeType::AssertStmt;
};

/** This node is a helpful annotation to do with permissions. If
 * 'is_produce' is set to true, this represents a producer node which
 * may also contain updates; otherwise, this represents a consumer
 * node. If the producer node contains updates, the body of the node
 * will be a block of 'produce' and 'update' in that order. In a
 * producer node, the access is read-write only (or write only if it
 * doesn't have updates). In a consumer node, the access is read-only.
 * None of this is actually enforced, the node is purely for informative
 * purposes to help out our analysis during lowering. For most
 * ProducerConsumer nodes, there is an associated enclosing Realize node
 * with the same name that creates the buffer being read from or written
 * to in the body of the ProducerConsumer. The exception is output
 * buffers, which are produced but have no Realize node.
 */
struct ProducerConsumer : public StmtNode<ProducerConsumer> {
    std::string name;
    bool is_producer;
    Stmt body;

    static Stmt make(const std::string &name, bool is_producer, Stmt body);

    /** Make a ProducerConsumer with the same name and producer/consumer flag as
     * this one, but with a new body. Returns this ProducerConsumer unchanged if
     * the new body is the same as the existing one. */
    Stmt with(const Stmt &body) const;

    static Stmt make_produce(const std::string &name, Stmt body);
    static Stmt make_consume(const std::string &name, Stmt body);

    static const IRNodeType _node_type = IRNodeType::ProducerConsumer;
};

/** Store a 'value' to the buffer called 'name' at a given 'index' if
 * 'predicate' is true. The buffer is interpreted as an array of the
 * same type as 'value'. The name may be the name of an enclosing
 * Allocate node, an output buffer, or any other symbol of type
 * Handle(). Assumed to not alias with loads or stores to different
 * names. */
struct Store : public StmtNode<Store> {
    std::string name;
    Expr predicate, value, index;
    // If it's a store to an output buffer, then this parameter points to it.
    Parameter param;

    // The alignment of the index. If the index is a vector, this is
    // the alignment of the first lane.
    ModulusRemainder alignment;

    // Whether this access should bypass the cache when supported by the target.
    bool is_streaming;

    static Stmt make(const std::string &name, Expr value, Expr index,
                     Parameter param, Expr predicate, ModulusRemainder alignment,
                     bool is_streaming);

    /** Make an unpredicated, non-streaming Store to an internal buffer, with no
     * parameter and no known alignment. */
    static Stmt make(const std::string &name, Expr value, Expr index);

    /** Make a Store to the same buffer as this one, but with new children.
     * Returns this Store unchanged if the new children are the same as the
     * existing ones. */
    Stmt with(const Expr &value, const Expr &index, const Expr &predicate, ModulusRemainder alignment) const;

    static const IRNodeType _node_type = IRNodeType::Store;
};

/** This defines the value of a function at a multi-dimensional
 * location. You should think of it as a store to a multi-dimensional
 * array. It gets lowered to a conventional Store node. The name must
 * correspond to an output buffer or the name of an enclosing Realize
 * node. Distinct coordinates are assumed to never alias (i.e. if this
 * is lowered using strides to a single-dimensional store, those strides
 * must not be zero.) */
struct Provide : public StmtNode<Provide> {
    std::string name;
    std::vector<Expr> values;
    std::vector<Expr> args;
    Expr predicate;

    static Stmt make(const std::string &name, const std::vector<Expr> &values, const std::vector<Expr> &args, const Expr &predicate);

    /** Make a Provide to the same Func as this one, but with new children.
     * Returns this Provide unchanged if the new children are the same as the
     * existing ones. */
    Stmt with(const std::vector<Expr> &values, const std::vector<Expr> &args,
              const Expr &predicate) const;

    static const IRNodeType _node_type = IRNodeType::Provide;
};

/** Allocate a scratch area called with the given name, type, and
 * size. The buffer lives for at most the duration of the body
 * statement, within which it may or may not be freed explicitly with
 * a Free node with a matching name. Allocation only occurs if the
 * condition evaluates to true. Within the body of the allocation,
 * defines a symbol with the given name and the type Handle(). */
struct Allocate : public StmtNode<Allocate> {
    std::string name;
    Type type;
    MemoryType memory_type;
    std::vector<Expr> extents;

    // A boolean condition that determines if the allocation needs to be made at all.
    Expr condition;

    // These override the code generator dependent malloc and free
    // equivalents if provided. If the new_expr succeeds, that is it
    // returns non-nullptr, the function named be free_function is
    // guaranteed to be called. The free function signature must match
    // that of the code generator dependent free (typically
    // halide_free). If free_function is left empty, code generator
    // default will be called.
    Expr new_expr;
    std::string free_function;

    // Extra padding elements to allow for overreads. Elements in the padding
    // have undetermined values, but are guaranteed safe to load.
    int padding;

    Stmt body;

    static Stmt make(const std::string &name, Type type, MemoryType memory_type,
                     const std::vector<Expr> &extents,
                     Expr condition, Stmt body,
                     Expr new_expr = Expr(), const std::string &free_function = std::string(), int padding = 0);

    /** Make an Allocate with the same name, type, memory type, custom
     * new/free, and padding as this one, but with new children. Returns this
     * Allocate unchanged if the new children are the same as the existing
     * ones. */
    Stmt with(const std::vector<Expr> &extents, const Expr &condition, const Stmt &body) const;

    /** As above, but also replacing the custom new expression. There is no
     * default for new_expr, because an undefined new_expr means "use the
     * default allocator" rather than "leave it alone". */
    Stmt with(const std::vector<Expr> &extents, const Expr &condition, const Stmt &body,
              const Expr &new_expr) const;

    /** A routine to check if the extents are all constants, and if so verify
     * the total size is less than 2^31 - 1. If the result is constant, but
     * overflows, this routine asserts. This returns 0 if the extents are
     * not all constants; otherwise, it returns the total constant allocation
     * size. Does not include any padding bytes. */
    static int32_t constant_allocation_size(const std::vector<Expr> &extents, const std::string &name);
    int32_t constant_allocation_size() const;

    static const IRNodeType _node_type = IRNodeType::Allocate;
};

/** Free the resources associated with the given buffer. */
struct Free : public StmtNode<Free> {
    std::string name;

    static Stmt make(const std::string &name);

    static const IRNodeType _node_type = IRNodeType::Free;
};

/** Allocate a multi-dimensional buffer of the given type and
 * size. Create some scratch memory that will back the function 'name'
 * over the range specified in 'bounds'. The bounds are a vector of
 * (min, extent) pairs for each dimension. Allocation only occurs if
 * the condition evaluates to true.
 */
struct Realize : public StmtNode<Realize> {
    std::string name;
    std::vector<Type> types;
    MemoryType memory_type;
    Region bounds;
    Expr condition;
    Stmt body;

    static Stmt make(const std::string &name, const std::vector<Type> &types, MemoryType memory_type, const Region &bounds, Expr condition, Stmt body);

    /** Make a Realize with the same name, types, and memory type as this one,
     * but with new children. Returns this Realize unchanged if the new children
     * are the same as the existing ones. */
    Stmt with(const Region &bounds, const Expr &condition, const Stmt &body) const;

    static const IRNodeType _node_type = IRNodeType::Realize;
};

/** A sequence of statements to be executed in-order. 'first' is never
 * a Block, so this can be treated as a linked list. */
struct Block : public StmtNode<Block> {
    Stmt first, rest;

    static Stmt make(Stmt first, Stmt rest);

    /** Make a Block with new children. Returns this Block unchanged if the new
     * children are the same as the existing ones. */
    Stmt with(const Stmt &first, const Stmt &rest) const;

    /** Construct zero or more Blocks to invoke a list of statements in order.
     * This method may not return a Block statement if stmts.size() <= 1. */
    static Stmt make(const std::vector<Stmt> &stmts);

    /** The inverse of the vector form of make. Unpacks a Stmt into the
     * sequence of non-Block Stmts it runs. An undefined Stmt unpacks to an
     * empty vector, and a non-Block Stmt unpacks to a vector of size one. */
    static std::vector<Stmt> to_vector(const Stmt &s);

    static const IRNodeType _node_type = IRNodeType::Block;
};

/** A pair of statements executed concurrently. Both statements are
 * joined before the Stmt ends. This is the parallel equivalent to
 * Block. */
struct Fork : public StmtNode<Fork> {
    Stmt first, rest;

    static Stmt make(Stmt first, Stmt rest);

    /** Make a Fork with new children. Returns this Fork unchanged if the new
     * children are the same as the existing ones. */
    Stmt with(const Stmt &first, const Stmt &rest) const;

    static const IRNodeType _node_type = IRNodeType::Fork;
};

/** An if-then-else block. 'else' may be undefined. */
struct IfThenElse : public StmtNode<IfThenElse> {
    Expr condition;
    Stmt then_case, else_case;

    static Stmt make(Expr condition, Stmt then_case, Stmt else_case = Stmt());

    /** Make an IfThenElse with new children. Note that else_case has no default
     * here, because an undefined else_case means "no else clause" rather than
     * "leave it alone". Returns this IfThenElse unchanged if the new children
     * are the same as the existing ones. */
    Stmt with(const Expr &condition, const Stmt &then_case, const Stmt &else_case) const;

    static const IRNodeType _node_type = IRNodeType::IfThenElse;
};

/** Evaluate and discard an expression, presumably because it has some side-effect. */
struct Evaluate : public StmtNode<Evaluate> {
    Expr value;

    static Stmt make(Expr v);

    /** Make an Evaluate of a new value. Returns this Evaluate unchanged if the
     * new value is the same as the existing one. */
    Stmt with(const Expr &value) const;

    static const IRNodeType _node_type = IRNodeType::Evaluate;
};

/** A function call. This can represent a call to some extern function
 * (like sin), but it's also our multi-dimensional version of a Load,
 * so it can be a load from an input image, or a call to another
 * halide function. These two types of call nodes don't survive all
 * the way down to code generation - the lowering process converts
 * them to Load nodes. */
struct Call : public ExprNode<Call> {
    std::string name;
    std::vector<Expr> args;
    typedef enum { Image,            ///< A load from an input image
                   Extern,           ///< A call to an external C-ABI function, possibly with side-effects
                   ExternCPlusPlus,  ///< A call to an external C-ABI function, possibly with side-effects
                   PureExtern,       ///< A call to a guaranteed-side-effect-free external function
                   Halide,           ///< A call to a Func
                   Intrinsic,        ///< A possibly-side-effecty compiler intrinsic, which has special handling during codegen
                   PureIntrinsic     ///< A side-effect-free version of the above.
    } CallType;
    CallType call_type;

    // Halide uses calls internally to represent certain operations
    // (instead of IR nodes). These are matched by name. Note that
    // these are deliberately char* (rather than std::string) so that
    // they can be referenced at static-initialization time without
    // risking ambiguous initialization order; we use a typedef to simplify
    // declaration.
    typedef const char *const ConstString;

    // enums for various well-known intrinsics. (It is not *required* that all
    // intrinsics have an enum entry here, but as a matter of style, it is recommended.)
    // Note that these are only used in the API; inside the node, they are translated
    // into a name. (To recover the name, call get_intrinsic_name().)
    //
    // Please keep this list sorted alphabetically; the specific enum values
    // are *not* guaranteed to be stable across time.
    enum IntrinsicOp {
        // keep-sorted start sticky_comments=yes

        abs,
        // Absolute difference between two values. absd(a, b) = abs(a - b), but
        // without overflow issues for integer types.
        absd,
        // Marks the point where assertions on input images should be inserted
        add_image_checks_marker,
        alloca,
        bitwise_and,
        bitwise_not,
        bitwise_or,
        bitwise_xor,
        // Converts a boolean to a mask. Scalar bools become -1 (all bits set) when true,
        // 0 when false. Vector bools are converted to proper vector masks.
        bool_to_mask,
        // Bundle multiple exprs together temporarily for analysis (e.g. CSE)
        bundle,
        // Takes a sequence of (condition, function) pairs, and calls the first
        // function for which the associated condition is true. Caches this
        // choice and directly calls the associated function on all subsequent
        // uses. Args to the containing function are passed through to the
        // callee. Used to implement multi-target switching.
        call_cached_indirect_function,
        // Casts a mask (boolean vector) to a different bit width
        cast_mask,
        // Concatenate bits of the args, with least significant bits as the
        // first arg (i.e. little-endian)
        concat_bits,
        count_leading_zeros,
        count_trailing_zeros,
        // cuda_await_copies(group) waits for every asynchronous copy in the
        // given group to have landed in shared memory. Appears in an Evaluate
        // node at the point where the copied data is first read.
        cuda_await_copies,
        // cuda_bypass_registers(value, group, func_name) marks a value that must be moved
        // to its destination without being materialized in registers, which the
        // CUDA backend does with the copy engine. It is only valid as the whole
        // value of a Store, and promises that the store is a copy the copy
        // engine can make: a dense, aligned, unpredicated run of 4, 8 or 16
        // bytes read from outside the kernel. `group` names a batch of such
        // copies that are waited for together by cuda_await_copies, and
        // `func_name` is the Func the store belonged to before the shared
        // allocations were packed together, for error messages.
        cuda_bypass_registers,
        debug_to_file,
        // Emitted (when profiling) for a device-only allocation that has no
        // host-side Allocate node: the buffer lives solely on the device, so
        // InjectHostDevBufferCopies elides its host allocation. Lets the
        // profiler, which tracks memory at host Allocate nodes, still see the
        // allocation and bill its size to the Func.
        // Args: (StringImm Func name, size in bytes, IntImm memory type).
        declare_allocation,
        // Declares that region required of a particular Func at this
        // scope. Injected by ScheduleFunctions and used by the profiler.
        declare_box_required_at_production,
        declare_box_required_at_realization,
        declare_box_required_at_root,
        // One loop nest level further in than the current compute_at, if not
        // already innermost. Used by the profiler to hint that a Func could be
        // computed more aggressively inside its consumers.
        declare_box_required_inwards,
        // Declares that a box region of an allocation has been touched (used by bounds inference)
        declare_box_touched,
        // Declares that the following stmt computes a particular stage of
        // a particular Func. Used by the profiler to bill points computed
        // in the pure def separately from points computed in update defs.
        // Args: (Variable<Handle> handle for the func, Int<32> stage_idx).
        declare_stage,
        div_round_to_zero,
        // A shuffle operation with runtime-varying indices.
        dynamic_shuffle,
        // Extract some contiguous slice of bits from the argument starting at
        // the nth bit, counting from the least significant bit, with the number
        // of bits determined by the return type.
        extract_bits,
        // Extracts a single element from a mask vector
        extract_mask_element,
        // fixed_to_float(x, k) reads the integer x as a fixed-point number with
        // k fractional bits: float(x) * 2^-k, where k is a positive constant
        // (broadcast to x's lanes).
        fixed_to_float,
        // Returns the runtime value of ARM SME streaming vscale (the vector length multiplier in streaming mode)
        get_runtime_streaming_vscale,
        // Returns the runtime value of ARM SVE vscale (the vector length multiplier)
        get_runtime_vscale,
        get_user_context,
        // Read a value held by another lane of the same group of gpu lanes.
        // Args are (value, x, width). The lanes are partitioned into groups
        // of width lanes, which must be a power of two no greater than 32
        // and correspond to aligned groups of hardware SIMD lanes. x is
        // the source lane relative to the current one (gpu_shuffle_down
        // reads lane + x, gpu_shuffle_up reads lane - x, and
        // gpu_shuffle_xor reads lane ^ x), or, for gpu_shuffle_idx, the
        // index of the source lane within the group. For all but
        // gpu_shuffle_idx, x must be the same in every lane. The result is
        // undefined if the source lane is outside the group or is
        // inactive. value must be a 32-bit scalar.
        gpu_shuffle_down,
        gpu_shuffle_idx,
        gpu_shuffle_up,
        gpu_shuffle_xor,
        gpu_thread_barrier,
        halving_add,
        halving_sub,
        // Hexagon HVX gather/scatter operations for indirect memory access
        hvx_gather,
        hvx_scatter,
        hvx_scatter_acc,
        hvx_scatter_release,
        if_then_else,
        // Vectorized if-then-else that operates on mask types
        if_then_else_mask,
        image_load,
        image_store,
        lerp,
        // Loop partitioning hints used to help identify the 'steady state' of
        // loops. likely marks an if condition expression as likely to be true,
        // or marks the side of a min or max node which dominates in the steady
        // state.  likely_if_innermost only applies the hint if this is the
        // innermost loop.
        likely,
        likely_if_innermost,
        // Loads a member from a typed struct (used for halide_buffer_t and
        // related structures)
        load_typed_struct_member,
        make_struct,
        // Marks an expression to be memoized (computed once and cached)
        memoize_expr,
        mod_round_to_zero,
        mul_shift_right,
        mux,
        // A pointer into a sub-range of another allocation.
        // offset_pointer(base, offset) returns the base pointer of the
        // allocation named by the Variable `base`, advanced by `offset`
        // elements (in units of the aliasing allocation's element type). Used
        // as the new_expr of an Allocate node to express that it aliases a
        // sub-range of a larger backing allocation. GPU allocation fusing emits
        // these so that per-Func names survive lowering (for the profiler and
        // for a readable conceptual stmt); they are folded into the indices of
        // loads and stores by inject_gpu_offload before GPU codegen.
        offset_pointer,
        popcount,
        prefetch,
        // Marks the point where profiling should start counting pipeline instances
        // (used to exclude bounds queries from profiling)
        profiling_enable_instance_marker,
        // Promises that a value is clamped to the given range. This allows the compiler
        // to optimize based on this assumption. promise_clamped is safe (adds a runtime check),
        // unsafe_promise_clamped skips the check.
        promise_clamped,
        random,
        // Registers a destructor function to be called when an object goes out
        // of scope. Used internally in codegen.
        register_destructor,
        // Runtime assertions. require checks the condition and errors if false.
        // require_mask is the vectorized version that operates on masks.
        require,
        require_mask,
        // Evaluates both arguments but returns the second one. Used to sequence side effects.
        return_second,
        // Round a floating point value to nearest integer, with ties going to even
        round,
        // Round a floating point value to nearest integer, with ties going away
        // from zero (C's round)
        round_half_away,
        rounding_halving_add,
        rounding_mul_shift_right,
        rounding_shift_left,
        rounding_shift_right,
        saturating_add,
        saturating_cast,
        saturating_sub,
        // Used to implement scatter and gather (see IROperator.h)
        scatter_gather,
        // Vectorized select that operates on mask types (similar to if_then_else_mask)
        select_mask,
        shift_left,
        shift_right,
        // Represents a signed integer overflow that occurred. Used to mark overflow points
        // rather than producing undefined behavior.
        signed_integer_overflow,
        size_of_halide_buffer_t,
        // Marks the point in lowering where the outermost skip stages checks
        // should be introduced.
        skip_stages_marker,
        // Takes a realization name and a loop variable. Declares that values of
        // the realization that were stored on earlier loop iterations of the
        // given loop are potentially loaded in this loop iteration somewhere
        // after this point. Must occur inside a Realize node and For node of
        // the given names but outside any corresponding ProducerConsumer
        // nodes. Communicates to storage folding that sliding window took
        // place.
        sliding_window_marker,
        // Compute (arg[0] + arg[1]) / 2, assuming arg[0] < arg[1].
        sorted_avg,
        // Single string-literal arg uniquely identifying a specialize()
        // branch. Injected by mark_specialization_branch()
        // (ScheduleFunctions.cpp) so sibling branches that are still
        // textually identical this early in lowering aren't merged by
        // Simplify before they've had a chance to diverge; stripped by
        // remove_specialization_branch_markers() (StorageFlattening.cpp).
        specialization_branch_marker,
        // Emits a target-specific memory fence after a Stage that
        // contains non-temporal (streaming) stores.
        stream_store_fence,
        // strict floating point ops. These are floating point ops that we would
        // like to optimize around (or let llvm optimize around) by treating
        // them as reals and ignoring the existence of nan and inf. Using these
        // intrinsics instead prevents any such optimizations.
        strict_add,
        strict_cast,
        strict_div,
        strict_eq,
        strict_fma,
        strict_le,
        strict_lt,
        strict_max,
        strict_min,
        strict_mul,
        strict_sub,
        // Convert a list of Exprs to a string
        stringify,
        // Read one element of one field out of a struct-typed value.
        // args = {struct value, field index as an IntImm, element index}.
        // The field's name is resolved to its index eagerly; the element index
        // is 0 for a scalar field.
        struct_field_read,
        // Construct a value of a struct type from its field elements, in
        // declaration order, flattened element-by-element (an array field
        // contributes array_extent args).
        struct_pack,
        // Query properties of the compiled-for target (resolved at compile-time)
        target_arch_is,
        target_bits,
        target_has_feature,
        target_natural_vector_size,
        target_os_is,
        // Takes the trace id of the pipeline. Marks where bounds inference
        // should emit the halide_trace_bounds_required events for the
        // pipeline's outermost loop level.
        trace_bounds_required_marker,
        // An undef is a magic value where storing it has no observable effect.
        undef,
        // Mark a code path as unreachable so that it can be dead-code eliminated.
        unreachable,
        // Promise an expression is bounded. Not checked. Injected by the
        // compiler itself during lowering when an early pass needs to
        // communicate boundedness to a later pass.
        unsafe_promise_clamped,
        // One-sided variants of widening_add, widening_mul, and widening_sub.
        // arg[0] + widen(arg[1])
        widen_right_add,
        // arg[0] * widen(arg[1])
        widen_right_mul,
        // arg[0] - widen(arg[1])
        widen_right_sub,
        widening_add,
        widening_mul,
        widening_shift_left,
        widening_shift_right,
        widening_sub,
        // Every intrinsic below takes the lane of the warp it runs in, because
        // its value depends on which lane that is and nothing else in its
        // arguments does. Without it a call whose other arguments are all
        // constants, such as wmma_lane_owns, could be hoisted out of the loop
        // over lanes. They are Intrinsic rather than PureIntrinsic only to stop
        // lets being hoisted out from under them, which makes instruction
        // selection in the backend harder.
        //
        // Permute this lane's tensor core accumulator (d) fragment up into a
        // whole matrix, leaving the entries this lane doesn't hold undefined.
        // wmma_fragment_to_matrix_d(M, N, K, fragment, lane)
        wmma_fragment_to_matrix_d,
        // Whether this lane holds each entry of an M x N tensor core
        // accumulator in its fragment. Used as the predicate of the store that
        // copies an accumulator out to memory.
        // wmma_lane_owns(M, N, K, lane)
        wmma_lane_owns,
        // Take this lane's share of a tensor core fragment out of a matrix.
        // The a operand is M x K, the b operand is K x N, and the accumulator
        // (c) is M x N. The mapping from matrix entry to lane is opaque,
        // because it isn't architecturally specified.
        //
        // The matrix argument is a Load of the whole of it, with its lanes in
        // row-major order; the layout in memory and the distance between its
        // rows or columns are recoverable from the index. The hardware can only
        // do this as part of a memory read, which is why the argument has to be
        // a Load rather than an arbitrary matrix value.
        // wmma_matrix_to_fragment_a(M, N, K, matrix, lane)
        // @{
        wmma_matrix_to_fragment_a,
        wmma_matrix_to_fragment_b,
        wmma_matrix_to_fragment_c,
        // @}
        // A tensor core matrix multiply-accumulate. The layouts say how the a
        // and b fragments were taken out of their matrices, which changes how
        // the hardware arranges them in registers. The accumulator's fragment
        // layout doesn't depend on how it was loaded, so it isn't a parameter.
        // wmma_mma(M, N, K, a_layout, b_layout, a, b, c, lane)
        wmma_mma,
        // keep-sorted end
        IntrinsicOpCount  // Sentinel: keep last.
    };

    static const char *get_intrinsic_name(IntrinsicOp op);

    // We also declare some symbolic names for some of the runtime
    // functions that we want to construct Call nodes to here to avoid
    // magic string constants and the potential risk of typos.
    HALIDE_EXPORT static ConstString
        buffer_get_dimensions,
        buffer_get_min,
        buffer_get_extent,
        buffer_get_stride,
        buffer_get_max,
        buffer_get_host,
        buffer_get_device,
        buffer_get_device_interface,
        buffer_get_shape,
        buffer_get_host_dirty,
        buffer_get_device_dirty,
        buffer_get_type,
        buffer_set_host_dirty,
        buffer_set_device_dirty,
        buffer_is_bounds_query,
        buffer_init,
        buffer_init_from_buffer,
        buffer_crop,
        buffer_set_bounds,
        trace;

    // If it's a call to another halide function, this call node holds
    // a possibly-weak reference to that function.
    FunctionPtr func;

    // If that function has multiple values, which value does this
    // call node refer to?
    int value_index;

    // If it's a call to an image, this call nodes hold a
    // pointer to that image's buffer
    Buffer<> image;

    // If it's a call to an image parameter, this call node holds a
    // pointer to that
    Parameter param;

    static Expr make(Type type, IntrinsicOp op, const std::vector<Expr> &args, CallType call_type,
                     FunctionPtr func = FunctionPtr(), int value_index = 0,
                     const Buffer<> &image = Buffer<>(), Parameter param = Parameter());

    static Expr make(Type type, const std::string &name, const std::vector<Expr> &args, CallType call_type,
                     FunctionPtr func = FunctionPtr(), int value_index = 0,
                     Buffer<> image = Buffer<>(), Parameter param = Parameter());

    /** Make the same call as this one, but with new args. Returns this Call
     * unchanged if the new args are the same as the existing ones. */
    Expr with(const std::vector<Expr> &args) const;

    /** Convenience constructor for calls to other halide functions. Pass
     * follow_global_wrappers = true when constructing a consumer's call to
     * 'func', so that a global wrapper (Func::in()) redirects it; pass false
     * only for a Func's reference to itself. */
    static Expr make(const Function &func, const std::vector<Expr> &args, int idx,
                     bool follow_global_wrappers);

    /** Convenience constructor for loads from concrete images */
    static Expr make(const Buffer<> &image, const std::vector<Expr> &args) {
        return make(image.type(), image.name(), args, Image, FunctionPtr(), 0, image, Parameter());
    }

    /** Convenience constructor for loads from images parameters */
    static Expr make(const Parameter &param, const std::vector<Expr> &args) {
        return make(param.type(), param.name(), args, Image, FunctionPtr(), 0, Buffer<>(), param);
    }

    /** Check if a call node is pure within a pipeline, meaning that
     * the same args always give the same result, and the calls can be
     * reordered, duplicated, unified, etc without changing the
     * meaning of anything. Not transitive - doesn't guarantee the
     * args themselves are pure. An example of a pure Call node is
     * sqrt. If in doubt, don't mark a Call node as pure. */
    bool is_pure() const {
        return (call_type == PureExtern ||
                call_type == Image ||
                call_type == PureIntrinsic);
    }

    /** Check if a call node operates independently per lane, meaning lane k
     * of the result depends only on lane k of each vector argument (with
     * scalar arguments broadcast across lanes), and extracting or slicing
     * lanes produces an equivalent Call of the sliced arguments.
     *
     * Inherently-scalar calls with scalar arguments satisfy this vacuously and
     * return true (unless cross-lane across threads, such as gpu_shuffle_*).
     * Scalar calls that consume vector arguments (such as make_struct packing
     * vectors or dp4a) and whole-vector/cross-lane intrinsics (such as
     * dynamic_shuffle, bundle, and wmma_*) return false.
     *
     * This is orthogonal to is_pure(): some impure calls (such as Extern,
     * if_then_else, and require) are lanewise and can be scalarized per lane,
     * whereas some pure intrinsics (such as dynamic_shuffle and bundle)
     * operate across lanes or require whole vectors. */
    bool is_lanewise() const;

    bool is_intrinsic() const {
        return (call_type == Intrinsic ||
                call_type == PureIntrinsic);
    }

    bool is_intrinsic(IntrinsicOp op) const {
        return is_intrinsic() && this->name == get_intrinsic_name(op);
    }

    bool is_intrinsic(std::initializer_list<IntrinsicOp> intrinsics) const {
        for (IntrinsicOp i : intrinsics) {
            if (is_intrinsic(i)) {
                return true;
            }
        }
        return false;
    }

    bool is_tag() const {
        return is_intrinsic({Call::likely, Call::likely_if_innermost});
    }

    /** Returns a pointer to a call node if the expression is a call to
     * one of the requested intrinsics. */
    static const Call *as_intrinsic(const Expr &e, std::initializer_list<IntrinsicOp> intrinsics) {
        if (const Call *c = e.as<Call>()) {
            for (IntrinsicOp i : intrinsics) {
                if (c->is_intrinsic(i)) {
                    return c;
                }
            }
        }
        return nullptr;
    }

    static const Call *as_tag(const Expr &e) {
        return as_intrinsic(e, {Call::likely, Call::likely_if_innermost});
    }

    bool is_extern() const {
        return (call_type == Extern ||
                call_type == ExternCPlusPlus ||
                call_type == PureExtern);
    }

    bool is_strict_float_intrinsic() const {
        return is_intrinsic(
            {Call::strict_add,
             Call::strict_cast,
             Call::strict_div,
             Call::strict_eq,
             Call::strict_fma,
             Call::strict_lt,
             Call::strict_le,
             Call::strict_max,
             Call::strict_min,
             Call::strict_mul,
             Call::strict_sub});
    }

    /** Does not include the strict_float intrinsics. */
    bool is_arithmetic_intrinsic() const {
        return is_intrinsic(
            {Call::widen_right_add,
             Call::widen_right_mul,
             Call::widen_right_sub,
             Call::widening_add,
             Call::widening_mul,
             Call::widening_sub,
             Call::saturating_add,
             Call::saturating_sub,
             Call::saturating_cast,
             Call::widening_shift_left,
             Call::widening_shift_right,
             Call::rounding_shift_right,
             Call::rounding_shift_left,
             Call::halving_add,
             Call::halving_sub,
             Call::rounding_halving_add,
             Call::rounding_mul_shift_right,
             Call::mul_shift_right,
             Call::sorted_avg});
    }

    static const IRNodeType _node_type = IRNodeType::Call;
};

/** A named variable. Might be a loop variable, function argument,
 * parameter, reduction variable, or something defined by a Let or
 * LetStmt node. */
struct Variable : public ExprNode<Variable> {
    std::string name;

    /** References to scalar parameters, or to the dimensions of buffer
     * parameters hang onto those expressions. */
    Parameter param;

    /** References to properties of literal image parameters. */
    Buffer<> image;

    /** Reduction variables hang onto their domains */
    ReductionDomain reduction_domain;

    static Expr make(Type type, const std::string &name) {
        return make(type, name, Buffer<>(), Parameter(), ReductionDomain());
    }

    static Expr make(Type type, const std::string &name, Parameter param) {
        return make(type, name, Buffer<>(), std::move(param), ReductionDomain());
    }

    static Expr make(Type type, const std::string &name, const Buffer<> &image) {
        return make(type, name, image, Parameter(), ReductionDomain());
    }

    static Expr make(Type type, const std::string &name, ReductionDomain reduction_domain) {
        return make(type, name, Buffer<>(), Parameter(), std::move(reduction_domain));
    }

    static Expr make(Type type, const std::string &name, Buffer<> image,
                     Parameter param, ReductionDomain reduction_domain);

    static const IRNodeType _node_type = IRNodeType::Variable;
};

/** A for loop. Execute the 'body' statement for all values of the
 * variable 'name' from 'min' to 'max' inclusive. There are four types
 * of For nodes. A 'Serial' for loop is a conventional one. In a
 * 'Parallel' for loop, each iteration of the loop happens in parallel
 * or in some unspecified order. In a 'Vectorized' for loop, each
 * iteration maps to one SIMD lane, and the whole loop is executed in
 * one shot. To lower successfully, the extent (max - min + 1) must be a
 * small integer constant (probably 4, 8, or 16), but this need not be
 * the case when the For loop is constructed. The lower pass
 * bound_constant_extent_loops will try to fix it. An 'Unrolled' for
 * loop compiles to a completely unrolled version of the loop. Each
 * iteration becomes its own statement. Again in this case, the extent
 * must ultimately end up a small integer constant or it will fail to
 * unroll.
 */
struct For : public StmtNode<For> {
    std::string name;
    Expr min, max;
    ForType for_type;
    DeviceAPI device_api;
    Stmt body;
    Partition partition_policy;

    static Stmt make(const std::string &name,
                     Expr min, Expr max,
                     ForType for_type, Partition partition_policy,
                     DeviceAPI device_api,
                     Stmt body);

    /** Make a For loop with the same name, for type, partition policy, and
     * device API as this one, but with new children. Returns this For unchanged
     * if the new children are the same as the existing ones. */
    Stmt with(const Expr &min, const Expr &max, const Stmt &body) const;

    bool is_unordered_parallel() const {
        return Halide::Internal::is_unordered_parallel(for_type);
    }
    bool is_parallel() const {
        return Halide::Internal::is_parallel(for_type);
    }

    Expr extent() const {
        return Add::make(Sub::make(max, min), 1);
    }

    static const IRNodeType _node_type = IRNodeType::For;
};

/** Decrement a semaphore 'count' times before executing the body. */
struct Acquire : public StmtNode<Acquire> {
    Expr semaphore;
    Expr count;
    Stmt body;

    static Stmt make(Expr semaphore, Expr count, Stmt body);

    /** Make an Acquire with new children. Returns this Acquire unchanged if the
     * new children are the same as the existing ones. */
    Stmt with(const Expr &semaphore, const Expr &count, const Stmt &body) const;

    static const IRNodeType _node_type = IRNodeType::Acquire;
};

/** Construct a new vector by taking elements from another sequence of
 * vectors. */
struct Shuffle : public ExprNode<Shuffle> {
    std::vector<Expr> vectors;

    /** Indices indicating which vector element to place into the
     * result. The elements are numbered by their position in the
     * concatenation of the vector arguments. */
    std::vector<int> indices;

    static Expr make(const std::vector<Expr> &vectors,
                     const std::vector<int> &indices);

    /** Convenience constructor for making a shuffle representing an
     * interleaving of vectors of the same length. */
    static Expr make_interleave(const std::vector<Expr> &vectors);

    /** Convenience constructor for making a shuffle representing an in-place
     * transpose of a row-major matrix with the given number of columns. The
     * output, interpreted as a row-major matrix, therefore has than number of
     * rows. For example, to turn the vector RGBRGBRGBRGB into RRRRGGGGBBBB cols
     * would be 3, and to do the reverse cols would be 4. */
    static Expr make_transpose(Expr e, int cols);

    /** Convenience constructor for making a shuffle representing a
     * concatenation of the vectors. */
    static Expr make_concat(const std::vector<Expr> &vectors);

    /** Convenience constructor for making a shuffle that repeats an entire
     * vector the given number of times. For example, with a factor of 3, ABCD
     * becomes ABCDABCDABCD. */
    static Expr make_broadcast(Expr vector, int factor);

    /** Convenience constructor for making a shuffle that repeats each lane of
     * a vector the given number of times. For example, with a factor of 3,
     * ABCD becomes AAABBBCCCDDD. */
    static Expr make_repeat_each_lane(Expr vector, int factor);

    /** Convenience constructor for making a shuffle representing a
     * contiguous subset of a vector. */
    static Expr make_slice(Expr vector, int begin, int stride, int size);

    /** Convenience constructor for making a shuffle representing
     * extracting a single element. */
    static Expr make_extract_element(Expr vector, int i);

    /** Check if this shuffle is an interleaving of the vector
     * arguments. */
    bool is_interleave() const;

    /** If this shuffle is an in-place transpose of a single vector, returns the
     * number of columns of the source matrix, or equivalently the number of rows
     * of the destination matrix, interpreting a vector as a matrix stored
     * row-major. Otherwise returns nullopt. */
    std::optional<int> is_transpose() const;

    /** If this shuffle repeats an entire single vector of at least two lanes
     * some number of times (at least two), returns the number of repeats.
     * Otherwise returns nullopt. For example: 0, 1, 2, 0, 1, 2, 0, 1, 2. */
    std::optional<int> is_broadcast() const;

    /** If this shuffle repeats each lane of a single vector of at least two
     * lanes some number of times (at least two), returns the number of
     * repeats. Otherwise returns nullopt. For example: 0, 0, 0, 1, 1, 1, 2, 2,
     * 2. */
    std::optional<int> is_repeat_each_lane() const;

    /** Check if this shuffle is a concatenation of the vector
     * arguments. */
    bool is_concat() const;

    /** Check if this shuffle is a contiguous strict subset of the
     * vector arguments, and if so, the offset and stride of the
     * slice. */
    ///@{
    struct Slice {
        int begin, stride;
    };
    std::optional<Slice> is_slice() const;
    ///@}

    /** Check if this shuffle is extracting a scalar from the vector
     * arguments. */
    bool is_extract_element() const;

    /** Returns the sequence of vector and lane indices that represent each
     * entry to be used for the shuffled vector */
    std::vector<std::pair<int, int>> vector_and_lane_indices() const;

    static const IRNodeType _node_type = IRNodeType::Shuffle;
};

/** Represent a multi-dimensional region of a Func or an ImageParam that
 * needs to be prefetched. */
struct Prefetch : public StmtNode<Prefetch> {
    std::string name;
    std::vector<Type> types;
    Region bounds;
    PrefetchDirective prefetch;
    Expr condition;

    Stmt body;

    static Stmt make(const std::string &name, const std::vector<Type> &types,
                     const Region &bounds,
                     const PrefetchDirective &prefetch,
                     Expr condition, Stmt body);

    /** Make a Prefetch of the same Func with the same directive as this one,
     * but with new children. Returns this Prefetch unchanged if the new
     * children are the same as the existing ones. */
    Stmt with(const Region &bounds, const Expr &condition, const Stmt &body) const;

    static const IRNodeType _node_type = IRNodeType::Prefetch;
};

/**
 * Represents a location where storage will be hoisted to for an
 * enclosed Realize node with a given name. Removed during lowering when
 * Realize nodes become Allocate nodes.
 */
struct HoistedStorage : public StmtNode<HoistedStorage> {
    std::string name;
    Stmt body;

    static Stmt make(const std::string &name,
                     Stmt body);

    /** Make a HoistedStorage with the same name as this one, but with a new
     * body. Returns this HoistedStorage unchanged if the new body is the same
     * as the existing one. */
    Stmt with(const Stmt &body) const;

    static const IRNodeType _node_type = IRNodeType::HoistedStorage;
};

/** The body operates atomically with respect to any other threads or
 *  any other vector lanes in enclosing parallel loops.  For enclosing
 *  parallel loops, typically this is implemented by an atomic operation
 *  (e.g. atomic add or atomic compare-and-swap).  However, if
 *  necessary, the node can access a mutex buffer through mutex_name and
 *  mutex_args, by lowering this node into calls to acquire and release
 *  the lock. For enclosing vector loops this lowers to horizontal
 *  reduction operators if possible (i.e. Shuffles and VectorReduce
 *  nodes). */
struct Atomic : public StmtNode<Atomic> {
    std::string producer_name;
    std::string mutex_name;  // empty string if not using mutex
    Stmt body;

    static Stmt make(const std::string &producer_name,
                     const std::string &mutex_name,
                     Stmt body);

    /** Make an Atomic over the same producer and mutex as this one, but with a
     * new body. Returns this Atomic unchanged if the new body is the same as
     * the existing one. */
    Stmt with(const Stmt &body) const;

    static const IRNodeType _node_type = IRNodeType::Atomic;
};

/** Marks the store(s) produced by the wrapped body as requesting
 * non-temporal (streaming) stores, as scheduled via Stage::stream_stores.
 * Created directly around a Provide node (or an Atomic node wrapping
 * one) during scheduling and is never nested. Consumed by storage flattening,
 * which uses it to set Store::is_streaming on the resulting Store node(s) and
 * then discards it. */
struct StreamingStore : public StmtNode<StreamingStore> {
    std::string producer_name;
    Stmt body;

    static Stmt make(const std::string &producer_name,
                     Stmt body);

    static const IRNodeType _node_type = IRNodeType::StreamingStore;
};

/** Marks the Halide-Func loads made while evaluating the wrapped body as
 * requesting non-temporal (streaming) loads, as scheduled via
 * Stage::stream_loads. If `names` is nullopt, every direct load of another
 * Func is streamed (except a self-load, which is never streamed);
 * otherwise only loads of Funcs named in `*names` are streamed. Created
 * directly around a Provide node during scheduling and is never nested.
 * Consumed by storage flattening, which uses it to set Load::is_streaming
 * on the resulting Load node(s) and then discards it. */
struct StreamingLoads : public StmtNode<StreamingLoads> {
    std::optional<std::vector<std::string>> names;
    Stmt body;

    static Stmt make(std::optional<std::vector<std::string>> names,
                     Stmt body);

    static const IRNodeType _node_type = IRNodeType::StreamingLoads;
};

/** Horizontally reduce a vector to a scalar or narrower vector using
 * the given commutative and associative binary operator. The reduction
 * factor is dictated by the number of lanes in the input and output
 * types. Groups of adjacent lanes are combined. The number of lanes
 * in the input type must be a divisor of the number of lanes of the
 * output type.  */
struct VectorReduce : public ExprNode<VectorReduce> {
    // 99.9% of the time people will use this for horizontal addition,
    // but these are all of our commutative and associative primitive
    // operators.
    typedef enum {
        Add,
        SaturatingAdd,
        Mul,
        Min,
        Max,
        And,
        Or,
    } Operator;

    Expr value;
    Operator op;

    static Expr make(Operator op, Expr vec, int lanes);

    static const IRNodeType _node_type = IRNodeType::VectorReduce;
};

}  // namespace Internal
}  // namespace Halide

#endif
