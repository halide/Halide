#ifndef HALIDE_IR_VISITOR_H
#define HALIDE_IR_VISITOR_H

#include <algorithm>
#include <cstdint>
#include <set>
#include <vector>

#include "IR.h"

/** \file
 * Defines the base class for things that recursively walk over the IR
 */

namespace Halide {
namespace Internal {

/** A base class for algorithms that need to recursively walk over the
 * IR. The default implementations just recursively walk over the
 * children. Override the ones you care about.
 */
class IRVisitor {
public:
    IRVisitor() = default;
    virtual ~IRVisitor() = default;

    inline void operator()(const Stmt &s) {
        s.accept(this);
    }

    inline void operator()(const Expr &e) {
        e.accept(this);
    }

    template<typename T>
    inline void operator()(const T *op) {
        visit(op);
    }

protected:
#define HALIDE_DECL_VISIT(T) \
    virtual void visit(const T *op);
    HALIDE_FOR_EACH_IR_NODE(HALIDE_DECL_VISIT)
#undef HALIDE_DECL_VISIT

private:
    friend struct IRNode;

    /** Call the visit method corresponding to op's node_type. */
    void dispatch(const IRNode *op);
};

/** A lambda-based IR visitor that accepts multiple lambdas for different
 * node types. */
template<typename... Lambdas>
struct LambdaVisitor final : IRVisitor {
    explicit LambdaVisitor(Lambdas... lambdas)
        : handlers(std::move(lambdas)...) {
    }

    /** Public helper to call the base visitor from lambdas. */
    template<typename T>
    void visit_base(const T *op) {
        IRVisitor::visit(op);
    }

private:
    LambdaOverloads<Lambdas...> handlers;

    template<typename T>
    auto visit_impl(const T *op) {
        // Catch lambdas that accidentally take non-const T* (e.g. For *
        // instead of const For *). Such lambdas silently never match.
        static_assert(!std::is_invocable_v<decltype(handlers), LambdaVisitor *, T *> ||
                          std::is_invocable_v<decltype(handlers), LambdaVisitor *, const T *>,
                      "visit_with lambda takes a non-const node pointer; use const T * instead");
        if constexpr (std::is_invocable_v<decltype(handlers), LambdaVisitor *, const T *>) {
            return handlers(this, op);
        } else {
            return this->visit_base(op);
        }
    }

protected:
#define HALIDE_CALL_VISIT_EXPR_IMPL(T) \
    void visit(const T *op) override { \
        this->visit_impl(op);          \
    }
    HALIDE_FOR_EACH_IR_EXPR(HALIDE_CALL_VISIT_EXPR_IMPL)
#undef HALIDE_CALL_VISIT_EXPR_IMPL
#define HALIDE_CALL_VISIT_STMT_IMPL(T) \
    void visit(const T *op) override { \
        this->visit_impl(op);          \
    }
    HALIDE_FOR_EACH_IR_STMT(HALIDE_CALL_VISIT_STMT_IMPL)
#undef HALIDE_CALL_VISIT_STMT_IMPL
};

template<typename... Lambdas>
void visit_with(const IRNode *ir, Lambdas &&...lambdas) {
    LambdaVisitor visitor{std::forward<Lambdas>(lambdas)...};
    // Each lambda must take two args: (auto *self, <some-pointer> op).
    // Test with const IntImm * (works for auto * params via deduction) and
    // nullptr_t (works for specific-type params via implicit conversion).
    constexpr bool all_take_two_args =
        ((std::is_invocable_v<Lambdas, decltype(&visitor), const IntImm *> ||
          std::is_invocable_v<Lambdas, decltype(&visitor), decltype(nullptr)>) &&
         ...);
    static_assert(all_take_two_args,
                  "All visit_with lambdas must take two arguments: (auto *self, const T *op)");
    ir->accept(&visitor);
}

template<typename... Lambdas>
void visit_with(const IRHandle &ir, Lambdas &&...lambdas) {
    visit_with(ir.get(), std::forward<Lambdas>(lambdas)...);
}

/** A base class for algorithms that walk recursively over the IR
 * without visiting the same node twice. This is for passes that are
 * capable of interpreting the IR as a DAG instead of a tree. */
class IRGraphVisitor : public IRVisitor {
public:
    inline void operator()(const Expr &e) {
        include(e);
    }
    inline void operator()(const Stmt &s) {
        include(s);
    }

protected:
    /** Compact open-addressed pointer hash set with inline small storage so
     * small DAGs perform zero heap allocations. */
    struct PtrHashSet {
        static constexpr size_t kInlineCap = 16;
        const IRNode *inline_slots[kInlineCap] = {};
        std::vector<const IRNode *> heap_slots;
        const IRNode **slots = inline_slots;
        size_t mask = kInlineCap - 1;
        size_t count = 0;

        PtrHashSet() = default;

        PtrHashSet(const PtrHashSet &other)
            : heap_slots(other.heap_slots), mask(other.mask), count(other.count) {
            if (other.slots == other.inline_slots) {
                std::copy_n(other.inline_slots, kInlineCap, inline_slots);
                slots = inline_slots;
            } else {
                slots = heap_slots.data();
            }
        }

        PtrHashSet &operator=(const PtrHashSet &other) {
            if (this != &other) {
                heap_slots = other.heap_slots;
                mask = other.mask;
                count = other.count;
                if (other.slots == other.inline_slots) {
                    std::copy_n(other.inline_slots, kInlineCap, inline_slots);
                    slots = inline_slots;
                } else {
                    slots = heap_slots.data();
                }
            }
            return *this;
        }

        PtrHashSet(PtrHashSet &&other) noexcept
            : heap_slots(std::move(other.heap_slots)), mask(other.mask), count(other.count) {
            if (other.slots == other.inline_slots) {
                std::copy_n(other.inline_slots, kInlineCap, inline_slots);
                std::fill_n(other.inline_slots, kInlineCap, nullptr);
                slots = inline_slots;
            } else {
                slots = heap_slots.data();
            }
            other.slots = other.inline_slots;
            other.mask = kInlineCap - 1;
            other.count = 0;
        }

        PtrHashSet &operator=(PtrHashSet &&other) noexcept {
            if (this != &other) {
                heap_slots = std::move(other.heap_slots);
                mask = other.mask;
                count = other.count;
                if (other.slots == other.inline_slots) {
                    std::copy_n(other.inline_slots, kInlineCap, inline_slots);
                    std::fill_n(other.inline_slots, kInlineCap, nullptr);
                    slots = inline_slots;
                } else {
                    slots = heap_slots.data();
                }
                other.slots = other.inline_slots;
                other.mask = kInlineCap - 1;
                other.count = 0;
            }
            return *this;
        }

        static HALIDE_ALWAYS_INLINE size_t hash_ptr(const IRNode *p) {
            uint64_t x = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(p)) >> 4;
            x ^= x >> 30;
            x *= 0xbf58476d1ce4e5b9ULL;
            x ^= x >> 27;
            return static_cast<size_t>(x);
        }

        void grow() {
            const size_t new_cap = (mask + 1) * 2;
            const size_t new_mask = new_cap - 1;
            std::vector<const IRNode *> new_table(new_cap, nullptr);
            const size_t old_cap = mask + 1;
            for (size_t i = 0; i < old_cap; i++) {
                if (const IRNode *p = slots[i]) {
                    size_t idx = hash_ptr(p) & new_mask;
                    while (new_table[idx] != nullptr) {
                        idx = (idx + 1) & new_mask;
                    }
                    new_table[idx] = p;
                }
            }
            heap_slots = std::move(new_table);
            slots = heap_slots.data();
            mask = new_mask;
        }

        // Insert a non-null pointer. Returns true iff newly inserted.
        HALIDE_ALWAYS_INLINE bool insert(const IRNode *p) {
            if ((count + 1) * 10 > (mask + 1) * 7) {
                grow();
            }
            size_t idx = hash_ptr(p) & mask;
            while (true) {
                const IRNode *cur = slots[idx];
                if (cur == nullptr) {
                    slots[idx] = p;
                    count++;
                    return true;
                }
                if (cur == p) {
                    return false;
                }
                idx = (idx + 1) & mask;
            }
        }
    };

    /** The nodes visited so far. Only includes nodes with a ref count greater
     * than one, because we know that nodes with a ref count of 1 will only be
     * visited once if their parents are only visited once. */
    PtrHashSet visited;

    /** By default these methods add the node to the visited set, and
     * return whether or not it was already there. If it wasn't there,
     * it delegates to the appropriate visit method. You can override
     * them if you like. */
    // @{
    virtual void include(const Expr &);
    virtual void include(const Stmt &);
    // @}

    /** These methods should call 'include' on the children to only
     * visit them if they haven't been visited already. */
    // @{
#define HALIDE_VISIT_OVERRIDE(T) \
    void visit(const T *) override;
    HALIDE_FOR_EACH_IR_NODE(HALIDE_VISIT_OVERRIDE)
#undef HALIDE_VISIT_OVERRIDE
    // @}
};

/** A visitor/mutator capable of passing arbitrary arguments to the
 * visit methods using CRTP and returning any types from them. All
 * Expr visitors must have the same signature, and all Stmt visitors
 * must have the same signature. Does not have default implementations
 * of the visit methods. */
template<typename T, typename ExprRet, typename StmtRet>
class VariadicVisitor {
private:
    template<typename... Args>
    ExprRet dispatch_expr(const BaseExprNode *node, Args &&...args) {
        if (node == nullptr) {
            return ExprRet{};
        }
        switch (node->node_type) {
#define HALIDE_SWITCH_EXPR(NT) \
    case IRNodeType::NT:       \
        return ((T *)this)->visit((const NT *)node, std::forward<Args>(args)...);
            HALIDE_FOR_EACH_IR_EXPR(HALIDE_SWITCH_EXPR)
#undef HALIDE_SWITCH_EXPR

        default:
            internal_error << "Unreachable";
        }
        return ExprRet{};
    }

    template<typename... Args>
    StmtRet dispatch_stmt(const BaseStmtNode *node, Args &&...args) {
        if (node == nullptr) {
            return StmtRet{};
        }
        switch (node->node_type) {
#define HALIDE_SWITCH_STMT(NT) \
    case IRNodeType::NT:       \
        return ((T *)this)->visit((const NT *)node, std::forward<Args>(args)...);
            HALIDE_FOR_EACH_IR_STMT(HALIDE_SWITCH_STMT)
#undef HALIDE_SWITCH_STMT

        default:
            internal_error << "Unreachable";
            break;
        }
        return StmtRet{};
    }

public:
    template<typename... Args>
    HALIDE_ALWAYS_INLINE StmtRet dispatch(const Stmt &s, Args &&...args) {
        return dispatch_stmt(s.get(), std::forward<Args>(args)...);
    }

    template<typename... Args>
    HALIDE_ALWAYS_INLINE StmtRet dispatch(Stmt &&s, Args &&...args) {
        return dispatch_stmt(s.get(), std::forward<Args>(args)...);
    }

    template<typename... Args>
    HALIDE_ALWAYS_INLINE ExprRet dispatch(const Expr &e, Args &&...args) {
        return dispatch_expr(e.get(), std::forward<Args>(args)...);
    }

    template<typename... Args>
    HALIDE_ALWAYS_INLINE ExprRet dispatch(Expr &&e, Args &&...args) {
        return dispatch_expr(e.get(), std::forward<Args>(args)...);
    }
};

}  // namespace Internal
}  // namespace Halide

#endif
