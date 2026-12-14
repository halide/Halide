#ifndef HALIDE_SIMPLIFY_VISITORS_H
#define HALIDE_SIMPLIFY_VISITORS_H

/** \file
 * The simplifier is separated into multiple compilation units with
 * this single shared header to speed up the build. This file is not
 * exported in Halide.h. */

#include "Bounds.h"
#include "ConstantInterval.h"
#include "IRMatch.h"
#include "IRPrinter.h"
#include "IRVisitor.h"
#include "Scope.h"

// Because this file is only included by the simplify methods and
// doesn't go into Halide.h, we're free to use any old names for our
// macros.

#define LOG_EXPR_MUTATIONS 0
#define LOG_STMT_MUTATIONS 0

// On old compilers, some visitors would use large stack frames,
// because they use expression templates that generate large numbers
// of temporary objects when they are built and matched against. If we
// wrap the expressions that imply lots of temporaries in a lambda, we
// can get these large frames out of the recursive path.
#define EVAL_IN_LAMBDA(x) (([&]() HALIDE_NEVER_INLINE { return (x); })())

namespace Halide {
namespace Internal {

class Simplify : public VariadicVisitor<Simplify, Expr, Stmt> {
    using Super = VariadicVisitor<Simplify, Expr, Stmt>;

public:
    Simplify(const Scope<Interval> *bi, const Scope<ModulusRemainder> *ai);

    struct ExprInfo {
        // We track constant integer bounds when they exist
        ConstantInterval bounds;
        // And the alignment of integer variables
        ModulusRemainder alignment;

        void trim_bounds_using_alignment() {
            if (alignment.modulus == 0) {
                bounds = ConstantInterval::single_point(alignment.remainder);
            } else if (alignment.modulus > 1) {
                if (bounds.min_defined) {
                    int64_t adjustment;
                    bool no_overflow = sub_with_overflow(64, alignment.remainder, mod_imp(bounds.min, alignment.modulus), &adjustment);
                    adjustment = mod_imp(adjustment, alignment.modulus);
                    int64_t new_min;
                    no_overflow &= add_with_overflow(64, bounds.min, adjustment, &new_min);
                    if (no_overflow) {
                        bounds.min = new_min;
                    }
                }
                if (bounds.max_defined) {
                    int64_t adjustment;
                    bool no_overflow = sub_with_overflow(64, mod_imp(bounds.max, alignment.modulus), alignment.remainder, &adjustment);
                    adjustment = mod_imp(adjustment, alignment.modulus);
                    int64_t new_max;
                    no_overflow &= sub_with_overflow(64, bounds.max, adjustment, &new_max);
                    if (no_overflow) {
                        bounds.max = new_max;
                    }
                }
            }

            if (bounds.is_single_point()) {
                alignment.modulus = 0;
                alignment.remainder = bounds.min;
            }

            if (bounds.is_bounded() && bounds.min > bounds.max) {
                // Impossible, we must be in unreachable code. TODO: surface
                // this to the simplify instance's in_unreachable flag.
                bounds.max = bounds.min;
            }
        }

        uint64_t largest_power_of_two_factor(uint64_t x) const {
            // Consider the bits of x from MSB to LSB. Say there are three
            // trailing zeros, and the four high bits are unknown:
            // a b c d 1 0 0 0
            // The largest power of two factor of a number is the trailing bits
            // up to and including the first 1. In this example that's 1000
            // (i.e. 8).
            // Negating is flipping the bits and adding one. First we flip:
            // ~a ~b ~c ~d 0 1 1 1
            // Then we add one:
            // ~a ~b ~c ~d 1 0 0 0
            // If we bitwise and this with the original, the unknown bits cancel
            // out, and we get left with just the largest power of two
            // factor. If we want a mask of the trailing zeros instead, we can
            // just subtract one.
            return x & -x;
        }

        void cast_to(Type t) {
            if (t.is_float()) {
                // Rounding is monotonic, so representable bounds survive it.
                constexpr int64_t limit = (int64_t)1 << 62;
                if (bounds.min_defined &&
                    !(bounds.min > -limit && t.can_represent(bounds.min))) {
                    bounds.min_defined = false;
                    bounds.min = 0;
                }
                if (bounds.max_defined &&
                    !(bounds.max < limit && t.can_represent(bounds.max))) {
                    bounds.max_defined = false;
                    bounds.max = 0;
                }
                // Alignment survives only if the value is an integer that
                // can't have been rounded.
                int significand_bits = 53;
                if (t.is_bfloat()) {
                    significand_bits = 8;
                } else if (t.bits() == 16) {
                    significand_bits = 11;
                } else if (t.bits() == 32) {
                    significand_bits = 24;
                }
                int64_t exact = (int64_t)1 << significand_bits;
                if (!(bounds >= -exact && bounds <= exact)) {
                    alignment = ModulusRemainder();
                }
                return;
            }

            if ((!t.is_int() && !t.is_uint()) || (t.is_int() && t.bits() >= 32)) {
                return;
            }

            // We've just done some infinite-integer operation on a bounded
            // integer type, and we need to project the bounds and alignment
            // back in-range.

            if (!t.can_represent(bounds)) {
                if (t.bits() >= 64) {
                    // Just preserve any power-of-two factor in the modulus. When
                    // alignment.modulus == 0, the value is some positive constant
                    // representable as any 64-bit integer type, so there's no
                    // wraparound.
                    if (alignment.modulus > 0) {
                        alignment.modulus = largest_power_of_two_factor(alignment.modulus);
                        alignment.remainder &= alignment.modulus - 1;
                    }
                } else {
                    // A narrowing integer cast that could possibly overflow adds
                    // some unknown multiple of 2^bits
                    alignment = alignment + ModulusRemainder(((int64_t)1 << t.bits()), 0);
                }
            }

            // For UInt64 constants, the remainder might not be representable as an int64
            if (t.bits() == 64 && t.is_uint() &&
                alignment.modulus == 0 && alignment.remainder < 0) {
                // Forget the leading two bits to get a representable modulus
                // and remainder.
                alignment.modulus = (int64_t)1 << 62;
                alignment.remainder = alignment.remainder & (alignment.modulus - 1);
            }

            bounds.cast_to(t);
        }

        // Mix in existing knowledge about this Expr
        void intersect(const ExprInfo &other) {
            if (!bounds.intersect_if_nonempty(other.bounds)) {
                // Impossible. We must be in unreachable code. TODO: It might
                // be nice to surface this to the simplify instance's
                // in_unreachable flag, but we'd have to be sure that it's going
                // to be caught at the right place.
                return;
            }
            alignment = ModulusRemainder::intersect(alignment, other.alignment);
            trim_bounds_using_alignment();
        }

        // An alternative representation for information about integers is that
        // certain bits have known values in the 2s complement
        // representation. This is a useful form for analyzing bitwise ops, so
        // we provide conversions to and from that representation. For narrow
        // types, this represent what the bits would be if they were sign or
        // zero-extended to 64 bits, so for uints the high bits are known to be
        // zero, and for ints it depends on whether or not we knew the high bit
        // to begin with.
        struct BitsKnown {
            // A mask which is 1 where we know the value of that bit
            uint64_t mask;
            // The actual value of the known bits
            uint64_t value;

            uint64_t known_zeros() const {
                return mask & ~value;
            }

            uint64_t known_ones() const {
                return mask & value;
            }

            bool all_bits_known() const {
                return mask == (uint64_t)(-1);
            }

            BitsKnown operator&(const BitsKnown &other) const {
                // Where either has known zeros, we have known zeros in the result
                uint64_t zeros = known_zeros() | other.known_zeros();
                // Where both have a known one, we have a known one in the result
                uint64_t ones = known_ones() & other.known_ones();
                return {zeros | ones, ones};
            }

            BitsKnown operator|(const BitsKnown &other) const {
                // Where either has known ones, we have known ones in the result
                uint64_t ones = known_ones() | other.known_ones();
                // Where both have a known zero, we have a known zero in the result.
                uint64_t zeros = known_zeros() & other.known_zeros();
                return {zeros | ones, ones};
            }

            BitsKnown operator^(const BitsKnown &other) const {
                // Unlike & and |, we need to know both bits to know anything.
                uint64_t new_mask = mask & other.mask;
                return {new_mask, (value ^ other.value) & new_mask};
            }
        };

        BitsKnown to_bits_known(const Type &type) const;
        void from_bits_known(BitsKnown known, const Type &type);
    };

    HALIDE_ALWAYS_INLINE
    void clear_expr_info(ExprInfo *info) {
        if (info) {
            *info = ExprInfo{};
        }
    }

    void set_expr_info_to_constant(ExprInfo *info, int64_t c) const {
        if (info) {
            info->bounds = ConstantInterval::single_point(c);
            info->alignment = ModulusRemainder{0, c};
        }
    }

    int64_t normalize_constant(const Type &t, int64_t c) {
        // If this is supposed to be an int32, but the constant is not
        // representable as an int32, we have a problem, because the Halide
        // simplifier is unsound with respect to int32 overflow (see
        // https://github.com/halide/Halide/issues/3245).

        // It's tempting to just say we return a signed_integer_overflow, for
        // which we know nothing, but if we're in this function we're making a
        // constant, so we clearly decided not to do that in the caller. Is this
        // a bug in the caller? No, this intentionally happens when
        // constant-folding narrowing casts, and changing that behavior to
        // return signed_integer_overflow breaks a bunch of real code, because
        // unfortunately that's how people express wrapping casts to int32. We
        // could return an ExprInfo that says "I know nothing", but we're also
        // returning a constant Expr, so the next mutation is just going to
        // infer everything there is to infer about a constant. The best we can
        // do at this point is just wrap to the right number of bits.
        int dropped_bits = 64 - t.bits();
        // Shift left as unsigned, since left-shifting a negative value is UB.
        if (t.is_int()) {
            c = (int64_t)((uint64_t)c << dropped_bits);
            c >>= dropped_bits;  // sign-extend
        } else if (t.is_uint()) {
            // For uints, normalization is considerably less problematic
            c = (int64_t)(((uint64_t)c << dropped_bits) >> dropped_bits);  // zero-extend
        }
        return c;
    }

    // We never want to return make_const anything in the simplifier without
    // also setting the ExprInfo, so shadow the global make_const.
    Expr make_const(const Type &t, int64_t c, ExprInfo *info) {
        if (t.is_uint() && c < 0) {
            // Wrap it around
            return make_const(t, (uint64_t)c, info);
        }
        c = normalize_constant(t, c);
        set_expr_info_to_constant(info, c);
        return Halide::Internal::make_const(t, c);
    }

    Expr make_const(const Type &t, uint64_t c, ExprInfo *info) {
        c = normalize_constant(t, c);

        if ((int64_t)c >= 0) {
            // This is representable as an int64_t
            set_expr_info_to_constant(info, (int64_t)c);
        } else if (info) {
            // If it's not representable as an int64, we can't express
            // everything we know about it in ExprInfo.
            // We can say that it's big:
            info->bounds = ConstantInterval::bounded_below(INT64_MAX);
            // And we can say what we know about the bottom 62 bits (2^62 is the
            // largest power of two we can represent as an int64_t):
            int64_t modulus = (int64_t)1 << 62;
            info->alignment = {modulus, (int64_t)c & (modulus - 1)};
        }
        return Halide::Internal::make_const(t, c);
    }

    HALIDE_ALWAYS_INLINE
    Expr make_const(const Type &t, double c, ExprInfo *info) {
        // We don't currently track information about floats
        return Halide::Internal::make_const(t, c);
    }

    HALIDE_ALWAYS_INLINE
    Expr const_false(int lanes, ExprInfo *info) {
        return make_const(UInt(1, lanes), (int64_t)0, info);
    }

    HALIDE_ALWAYS_INLINE
    Expr const_true(int lanes, ExprInfo *info) {
        return make_const(UInt(1, lanes), (int64_t)1, info);
    }

#if (LOG_EXPR_MUTATIONS || LOG_STMT_MUTATIONS)
    int debug_indent = 0;
#endif

#if LOG_EXPR_MUTATIONS
    Expr mutate(const Expr &e, ExprInfo *b) {
        internal_assert(debug_indent >= 0);
        const std::string spaces(debug_indent, ' ');
        debug(1) << spaces << "Simplifying Expr: " << e << "\n";
        debug_indent++;
        Expr new_e = Super::dispatch(e, b);
        debug_indent--;
        if (!new_e.same_as(e)) {
            debug(1)
                << spaces << "Before: " << e << "\n"
                << spaces << "After:  " << new_e << "\n";
            if (b) {
                debug(1)
                    << spaces << "Bounds: " << b->bounds << " " << b->alignment << "\n";
                if (auto i = as_const_int(new_e)) {
                    internal_assert(b->bounds.contains(*i))
                        << e << "\n"
                        << new_e << "\n"
                        << b->bounds;
                } else if (auto i = as_const_uint(new_e)) {
                    internal_assert(b->bounds.contains(*i))
                        << e << "\n"
                        << new_e << "\n"
                        << b->bounds;
                }
                if (new_e.type().is_uint() &&
                    new_e.type().bits() < 64 &&
                    !is_signed_integer_overflow(new_e)) {
                    internal_assert(b->bounds.min_defined && b->bounds.min >= 0)
                        << e << "\n"
                        << new_e << "\n"
                        << b->bounds;
                }
            }
        }
        internal_assert(e.type() == new_e.type());
        return new_e;
    }

#else
    HALIDE_ALWAYS_INLINE
    Expr mutate(const Expr &e, ExprInfo *b) {
        // This gets inlined into every call to mutate, so do not add any code here.
        return Super::dispatch(e, b);
    }
#endif

#if LOG_STMT_MUTATIONS
    Stmt mutate(const Stmt &s) {
        const std::string spaces(debug_indent, ' ');
        debug(1) << spaces << "Simplifying Stmt: " << s << "\n";
        debug_indent++;
        Stmt new_s = Super::dispatch(s);
        debug_indent--;
        if (!new_s.same_as(s)) {
            debug(1)
                << spaces << "Before: " << s << "\n"
                << spaces << "After:  " << new_s << "\n";
        }
        return new_s;
    }
#else
    Stmt mutate(const Stmt &s) {
        return Super::dispatch(s);
    }
#endif

    // Returns true iff t is an integral type where overflow is undefined
    HALIDE_ALWAYS_INLINE
    bool no_overflow_int(Type t) {
        return t.is_int() && t.bits() >= 32;
    }

    HALIDE_ALWAYS_INLINE
    bool no_overflow_scalar_int(Type t) {
        return t.is_scalar() && no_overflow_int(t);
    }

    // Returns true iff t does not have a well defined overflow behavior.
    HALIDE_ALWAYS_INLINE
    bool no_overflow(Type t) {
        return t.is_float() || no_overflow_int(t);
    }

    struct VarInfo {
        Expr replacement;
        int old_uses, new_uses;
    };

    // Tracked for all let vars
    Scope<VarInfo> var_info;

    // Only tracked for integer let vars
    Scope<ExprInfo> bounds_and_alignment_info;

    // Bounds and alignment of free variables, lazily copied into
    // bounds_and_alignment_info on first lookup.
    const Scope<Interval> *outer_bounds;
    const Scope<ModulusRemainder> *outer_alignment;
    const ExprInfo *find_outer_bounds_and_alignment_info(const std::string &name);

    HALIDE_ALWAYS_INLINE
    const ExprInfo *find_bounds_and_alignment_info(const std::string &name) {
        if (const ExprInfo *info = bounds_and_alignment_info.find(name)) {
            return info;
        }
        return find_outer_bounds_and_alignment_info(name);
    }

    /** Looks up the alignment of let and free vars (see
     * find_bounds_and_alignment_info), for analyses that take an
     * AlignmentLookup. */
    AlignmentLookup let_var_alignment() {
        return [this](const std::string &name) {
            const ExprInfo *info = find_bounds_and_alignment_info(name);
            return info ? info->alignment : ModulusRemainder{};
        };
    }

    /** Whether e is known to lie in [lo, hi): an integer constant, or a
     * variable with known constant bounds (see
     * find_bounds_and_alignment_info), or a broadcast of either. Doesn't
     * simplify or build any IR, so it is safe to call with the raw node a
     * rewrite rule has bound to a wildcard (see IRMatcher::in_range). Returns
     * false when nothing is known. */
    bool known_in_range(const BaseExprNode *e, int64_t lo, int64_t hi);

    // Symbols used by rewrite rules
    IRMatcher::Wild<0> x;
    IRMatcher::Wild<1> y;
    IRMatcher::Wild<2> z;
    IRMatcher::Wild<3> w;
    IRMatcher::Wild<4> u;
    IRMatcher::Wild<5> v;
    IRMatcher::WildConst<0> c0;
    IRMatcher::WildConst<1> c1;
    IRMatcher::WildConst<2> c2;
    IRMatcher::WildConst<3> c3;
    IRMatcher::WildConst<4> c4;
    IRMatcher::WildConst<5> c5;

    // Tracks whether or not we're inside a vector loop. Certain
    // transformations are not a good idea if the code is to be
    // vectorized.
    bool in_vector_loop = false;

    // Tracks whether or not the current IR is unconditionally unreachable.
    bool in_unreachable = false;

    // If we encounter a reference to a buffer (a Load, Store, Call,
    // or Provide), there's an implicit dependence on some associated
    // symbols.
    void found_buffer_reference(const std::string &name, size_t dimensions = 0);

    // Put the args to a commutative op in a canonical order
    HALIDE_ALWAYS_INLINE
    bool should_commute(const Expr &a, const Expr &b) {
        if (a.node_type() < b.node_type()) {
            return true;
        } else if (a.node_type() > b.node_type()) {
            return false;
        } else if (a.node_type() == IRNodeType::Variable) {
            const Variable *va = a.as<Variable>();
            const Variable *vb = b.as<Variable>();
            if (va->param.defined() && !vb->param.defined()) {
                return true;
            } else if (!va->param.defined() && vb->param.defined()) {
                return false;
            } else {
                return va->name.compare(vb->name) > 0;
            }
        } else {
            return false;
        }
    }

    std::set<Expr, IRDeepCompare> truths, falsehoods;

    /** What we know about an affine difference between a pair of Exprs. Every
     * comparison we learn from becomes a statement about (coeff_a * a -
     * coeff_b * b), with a and b peeled down to base terms and (coeff_a,
     * coeff_b) the coprime, sign-canonical coefficient pair (see
     * peel_affine_terms). For a plain comparison both are 1: a < b puts it at
     * most -1, !(a < b) at least 0, a == b exactly 0. The complement of a
     * half-line is a half-line, so only a negated equality fails to be an
     * interval, and that is a single point removed -- hence invert. */
    struct KnownBound {
        Expr a, b;
        ConstantInterval diff;
        // If set, the combination is known *not* to lie in diff, which is
        // then always a single point. Only a != b produces one of these.
        bool invert = false;
        int64_t coeff_a = 1, coeff_b = 1;
        // The hashes of a and b, kept here so that walking a chain of records
        // reads only the records, not the nodes they point to.
        uint32_t hash_a = 0, hash_b = 0;
        // The next record in the same bucket, or -1 at the end of the chain.
        int32_t next = -1;
    };
    std::vector<KnownBound> known_bounds;

    // The records are chained per bucket of their pair key, so that a query
    // walks the few records that could be about its pair rather than the whole
    // table. A pipeline's asserts alone can put hundreds of facts in scope for
    // its entire body. The heads are allocated on the first record, so a
    // simplifier that never learns a difference, which is most of them, pays
    // nothing for them.
    static constexpr int difference_buckets = 256;
    std::vector<int32_t> difference_heads;

    /** Everything the facts tell us about (a - b), without building any IR.
     * The arguments are borrowed, so this is safe to call with the raw nodes a
     * rewrite rule has bound to its wildcards. */
    ConstantInterval known_difference(const BaseExprNode *a, const BaseExprNode *b);

    /** As known_difference, but for the linear combination (ca * a - cb * b).
     * For rules holding a constant multiplier (a matched WildConst, say) that
     * sits outside a or b's own IR, where peeling can't find it. */
    ConstantInterval known_linear_difference(const BaseExprNode *a, int64_t ca,
                                             const BaseExprNode *b, int64_t cb);

    // Helpers over the above, for use as rewrite rule predicates. They return
    // false when nothing is known, so such a rule simply doesn't fire.
    bool known_min_diff(const BaseExprNode *a, int64_t ca, const BaseExprNode *b, int64_t cb, int64_t *result);
    bool known_max_diff(const BaseExprNode *a, int64_t ca, const BaseExprNode *b, int64_t cb, int64_t *result);

    /** Bounds on the Euclidean remainder (a % modulus), without building or
     * simplifying any IR. Uses modulus_remainder (with let_var_alignment) and
     * known constant bounds. */
    ConstantInterval known_mod_bounds(const BaseExprNode *a, int64_t modulus);

    // Helpers over the above, for use as rewrite rule predicates (min_mod/max_mod).
    bool known_min_mod(const BaseExprNode *a, int64_t modulus, int64_t *result);
    bool known_max_mod(const BaseExprNode *a, int64_t modulus, int64_t *result);

    // How deeply are we nested inside the conditions of can_prove predicates?
    // Proving such a condition recursively invokes the simplifier on it, so a
    // rule whose left-hand side also matches something built while proving its
    // own predicate recurses without bound. Bound it.
    //
    // The work grows sharply with this limit -- on an adversarial nest of
    // min(x, y) - min(z, w) it is roughly 0.02s at 1 or 2, 0.11s at 3 and 0.72s
    // at 4 -- while no rule needs the depth: instrumenting every correctness
    // test shows the deepest nesting any of them reaches is one. So this is
    // already a level of headroom over anything observed.
    int can_prove_depth = 0;
    static constexpr int max_can_prove_depth = 2;

    // Is there anything a min_diff/max_diff predicate could look up? Used to
    // gate rules whose predicates are only ever provable from facts learned
    // higher up in the IR, so that we don't pay for them in the common case.
    bool has_facts() const {
        return !truths.empty() || !falsehoods.empty();
    }

    // Is there anything a min_diff or max_diff predicate could look up? Only a
    // comparison of non-overflowing integers leaves a record here, so this is
    // strictly narrower than has_facts: a boolean fact, or a fact about a type
    // that can wrap, satisfies that one while leaving this table empty. Rules
    // that ask about differences must gate on this, or they spend a lookup on
    // a table that cannot answer.
    bool has_difference_facts() const {
        return !known_bounds.empty();
    }

    // Symmetric key for a pair. Xoring two equal hashes gives zero whatever
    // they were, so key that case by the hash itself rather than letting every
    // pair of equal-hashing operands share the one bit.
    HALIDE_ALWAYS_INLINE
    static uint32_t difference_key(uint32_t fa, uint32_t fb) {
        return fa == fb ? fa * 0x9e3779b9u : (fa ^ fb);
    }

    // The bucket of a pair key. It has to come from mixed bits rather than
    // from the bottom of the key: an Expr's hash carries its node type in the
    // low bits, so indexing by those puts every pair of the same two kinds in
    // one bucket.
    HALIDE_ALWAYS_INLINE
    static uint32_t difference_bucket(uint32_t key) {
        constexpr int bits = 8;
        static_assert(difference_buckets == (1 << bits));
        return (key * 0x9e3779b9u) >> (32 - bits);
    }

    // Replace exprs known to be truths or falsehoods with const_true or
    // const_false. Used to inject everything currently known into the
    // conditions of can_prove predicates in rewrite rules.
    Expr substitute_facts(const Expr &e);

    // Simplify the condition of a can_prove predicate in a rewrite rule, using
    // everything currently known.
    Expr simplify_can_prove_condition(const Expr &e);

    // Is a boolean Expr already known to be true? Unlike can_prove this only
    // looks the condition up in the facts, without simplifying anything.
    bool is_known_true(const Expr &e);

    struct ScopedFact {
        Simplify *simplify;

        std::vector<const Variable *> pop_list;
        std::vector<const Variable *> bounds_pop_list;
        std::set<Expr, IRDeepCompare> truths, falsehoods;
        // Everything in the simplifier's known_bounds from this index on was
        // pushed by this scope, and is popped again when it ends.
        size_t known_bounds_size = 0;

        void learn_false(const Expr &fact);
        void learn_true(const Expr &fact);
        void learn_upper_bound(const Variable *v, int64_t val);
        void learn_lower_bound(const Variable *v, int64_t val);
        // Record what a comparison says about the difference between its sides.
        void learn_difference(const Expr &a, const Expr &b, const ConstantInterval &diff, bool invert);

        // Replace exprs known to be truths or falsehoods with const_true or const_false.
        Expr substitute_facts(const Expr &e);
        Stmt substitute_facts(const Stmt &s);

        ScopedFact(Simplify *s)
            : simplify(s), known_bounds_size(s->known_bounds.size()) {
        }
        ~ScopedFact();

        // allow move but not copy
        ScopedFact(const ScopedFact &that) = delete;
        // Not defaulted: the moved-from object must not undo anything in its
        // destructor. The containers below would be empty after a move and so
        // would be harmless, but known_bounds_size would survive and truncate
        // away the facts this scope had just learned.
        ScopedFact(ScopedFact &&that) noexcept
            : simplify(that.simplify),
              pop_list(std::move(that.pop_list)),
              bounds_pop_list(std::move(that.bounds_pop_list)),
              truths(std::move(that.truths)),
              falsehoods(std::move(that.falsehoods)),
              known_bounds_size(that.known_bounds_size) {
            that.simplify = nullptr;
        }
    };

    // Tell the simplifier to learn from and exploit a boolean
    // condition, over the lifetime of the returned object.
    ScopedFact scoped_truth(const Expr &fact) {
        ScopedFact f(this);
        f.learn_true(fact);
        return f;
    }

    // Tell the simplifier to assume a boolean condition is false over
    // the lifetime of the returned object.
    ScopedFact scoped_falsehood(const Expr &fact) {
        ScopedFact f(this);
        f.learn_false(fact);
        return f;
    }

    Stmt mutate_let_body(const Stmt &s, ExprInfo *) {
        return mutate(s);
    }
    Expr mutate_let_body(const Expr &e, ExprInfo *info) {
        return mutate(e, info);
    }

    template<typename T, typename Body>
    HALIDE_NEVER_INLINE Body simplify_let_inner(const T *op, ExprInfo *info, std::vector<ScopedBinding<VarInfo>> &substituted);

    template<typename T, typename Body>
    Body simplify_let(const T *op, ExprInfo *info);

    Expr visit(const IntImm *op, ExprInfo *info);
    Expr visit(const UIntImm *op, ExprInfo *info);
    Expr visit(const FloatImm *op, ExprInfo *info);
    Expr visit(const StringImm *op, ExprInfo *info);
    Expr visit(const Broadcast *op, ExprInfo *info);
    Expr visit(const Cast *op, ExprInfo *info);
    Expr visit(const Reinterpret *op, ExprInfo *info);
    Expr visit(const Variable *op, ExprInfo *info);
    Expr visit(const Add *op, ExprInfo *info);
    Expr visit(const Sub *op, ExprInfo *info);
    Expr visit(const Mul *op, ExprInfo *info);
    Expr visit(const Div *op, ExprInfo *info);
    Expr visit(const Mod *op, ExprInfo *info);
    Expr visit(const Min *op, ExprInfo *info);
    Expr visit(const Max *op, ExprInfo *info);
    Expr visit(const EQ *op, ExprInfo *info);
    Expr visit(const NE *op, ExprInfo *info);
    Expr visit(const LT *op, ExprInfo *info);
    Expr visit(const LE *op, ExprInfo *info);
    Expr visit(const GT *op, ExprInfo *info);
    Expr visit(const GE *op, ExprInfo *info);
    Expr visit(const And *op, ExprInfo *info);
    Expr visit(const Or *op, ExprInfo *info);
    Expr visit(const Not *op, ExprInfo *info);
    Expr visit(const Select *op, ExprInfo *info);
    Expr visit(const Ramp *op, ExprInfo *info);
    Stmt visit(const IfThenElse *op);
    Expr visit(const Load *op, ExprInfo *info);
    Expr visit(const Call *op, ExprInfo *info);
    Expr visit(const Shuffle *op, ExprInfo *info);
    Expr visit(const VectorReduce *op, ExprInfo *info);
    Expr visit(const Let *op, ExprInfo *info);
    Stmt visit(const LetStmt *op);
    Stmt visit(const AssertStmt *op);
    Stmt visit(const For *op);
    Stmt visit(const Provide *op);
    Stmt visit(const Store *op);
    Stmt visit(const Allocate *op);
    Stmt visit(const Evaluate *op);
    Stmt visit(const ProducerConsumer *op);
    Stmt visit(const Block *op);
    Stmt visit(const Realize *op);
    Stmt visit(const Prefetch *op);
    Stmt visit(const Free *op);
    Stmt visit(const Acquire *op);
    Stmt visit(const Fork *op);
    Stmt visit(const Atomic *op);
    Stmt visit(const StreamingStore *op);
    Stmt visit(const StreamingLoads *op);
    Stmt visit(const HoistedStorage *op);

    std::pair<std::vector<Expr>, bool> mutate_with_changes(const std::vector<Expr> &old_exprs);
};

}  // namespace Internal
}  // namespace Halide

#endif
