#ifndef HALIDE_INTERVAL_H
#define HALIDE_INTERVAL_H

/** \file
 * Defines the Interval class
 */

#include "Expr.h"

namespace Halide {
namespace Internal {

/** A class to represent ranges of Exprs. Can be unbounded above or below. */
struct Interval {

    /** Exprs to represent positive and negative infinity */
#ifdef COMPILING_HALIDE
    static HALIDE_ALWAYS_INLINE Expr pos_inf() {
        return pos_inf_expr;
    }
    static HALIDE_ALWAYS_INLINE Expr neg_inf() {
        return neg_inf_expr;
    }
    static HALIDE_ALWAYS_INLINE const Expr &pos_inf_ref() {
        return pos_inf_expr;
    }
    static HALIDE_ALWAYS_INLINE const Expr &neg_inf_ref() {
        return neg_inf_expr;
    }
#else
    static Expr pos_inf() {
        return pos_inf_noinline();
    }
    static Expr neg_inf() {
        return neg_inf_noinline();
    }
    static const Expr &pos_inf_ref() {
        return pos_inf_noinline_ref();
    }
    static const Expr &neg_inf_ref() {
        return neg_inf_noinline_ref();
    }
#endif

    /** The lower and upper bound of the interval. They are included
     * in the interval. */
    Expr min, max;

    /** A default-constructed Interval is everything */
    HALIDE_ALWAYS_INLINE Interval()
        : min(neg_inf_ref()), max(pos_inf_ref()) {
    }

    /** Construct an interval from a lower and upper bound. */
    HALIDE_ALWAYS_INLINE Interval(const Expr &min, const Expr &max)
        : min(min), max(max) {
        internal_assert(min.defined() && max.defined());
    }

    /** The interval representing everything. */
    static HALIDE_ALWAYS_INLINE Interval everything() {
        return Interval(neg_inf_ref(), pos_inf_ref());
    }

    /** The interval representing nothing. */
    static HALIDE_ALWAYS_INLINE Interval nothing() {
        return Interval(pos_inf_ref(), neg_inf_ref());
    }

    /** Construct an interval representing a single point */
    static HALIDE_ALWAYS_INLINE Interval single_point(const Expr &e) {
        return Interval(e, e);
    }

    /** Is the interval the empty set */
    HALIDE_ALWAYS_INLINE bool is_empty() const {
        return min.same_as(pos_inf_ref()) || max.same_as(neg_inf_ref());
    }

    /** Is the interval the entire range */
    HALIDE_ALWAYS_INLINE bool is_everything() const {
        return min.same_as(neg_inf_ref()) && max.same_as(pos_inf_ref());
    }

    /** Is the interval just a single value (min == max) */
    bool is_single_point() const;

    /** Is the interval a particular single value */
    bool is_single_point(const Expr &e) const;

    /** Does the interval have a finite least upper bound */
    HALIDE_ALWAYS_INLINE bool has_upper_bound() const {
        return !max.same_as(pos_inf_ref()) && !is_empty();
    }

    /** Does the interval have a finite greatest lower bound */
    HALIDE_ALWAYS_INLINE bool has_lower_bound() const {
        return !min.same_as(neg_inf_ref()) && !is_empty();
    }

    /** Does the interval have a finite upper and lower bound */
    HALIDE_ALWAYS_INLINE bool is_bounded() const {
        return !max.same_as(pos_inf_ref()) && !min.same_as(neg_inf_ref()) && !is_empty();
    }

    /** Is the interval the same as another interval */
    HALIDE_ALWAYS_INLINE bool same_as(const Interval &other) const {
        return min.same_as(other.min) && max.same_as(other.max);
    }

    /** Expand the interval to include another Interval */
    void include(const Interval &i);

    /** Expand the interval to include an Expr */
    void include(const Expr &e);

    /** Construct the smallest interval containing two intervals. */
    static Interval make_union(const Interval &a, const Interval &b);

    /** Construct the largest interval contained within two other intervals. */
    static Interval make_intersection(const Interval &a, const Interval &b);

    /** An eagerly-simplifying max of two Exprs that respects infinities. */
    static Expr make_max(const Expr &a, const Expr &b);

    /** An eagerly-simplifying min of two Exprs that respects infinities. */
    static Expr make_min(const Expr &a, const Expr &b);

    /** Equivalent to same_as. Exists so that the autoscheduler can
     * compare two map<string, Interval> for equality in order to
     * cache computations. */
    HALIDE_ALWAYS_INLINE bool operator==(const Interval &other) const {
        return min.same_as(other.min) && max.same_as(other.max);
    }

private:
    static Expr neg_inf_expr, pos_inf_expr;

    // Never used inside libHalide; provided for Halide tests, to avoid needing to export
    // data fields in some build environments.
    static Expr pos_inf_noinline();
    static Expr neg_inf_noinline();
    static const Expr &pos_inf_noinline_ref();
    static const Expr &neg_inf_noinline_ref();
};

}  // namespace Internal
}  // namespace Halide

#endif
