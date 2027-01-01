#include <algorithm>
#include <cctype>
#include <cstdint>
#include <set>

#include "CSE.h"
#include "IREquality.h"
#include "IRMutator.h"
#include "IROperator.h"
#include "IRVisitor.h"
#include "Scope.h"
#include "Simplify.h"

namespace Halide {
namespace Internal {

using std::pair;
using std::string;
using std::vector;

namespace {

inline bool is_const_node(const BaseExprNode *p) {
    switch (p->node_type) {
    case IRNodeType::IntImm:
    case IRNodeType::UIntImm:
    case IRNodeType::FloatImm:
    case IRNodeType::StringImm:
        return true;
    case IRNodeType::Cast:
        return is_const_node(((const Cast *)(p))->value.get());
    case IRNodeType::Broadcast:
        return is_const_node(((const Broadcast *)(p))->value.get());
    case IRNodeType::Ramp: {
        const auto *r = (const Ramp *)(p);
        return is_const_node(r->base.get()) && is_const_node(r->stride.get());
    }
    default:
        return false;
    }
}

// Some expressions are not worth lifting out into lets, even if they
// occur redundantly many times. They may also be illegal to lift out
// (e.g. calls with side-effects).
// This list should at least avoid lifting the same cases as that of the
// simplifier for lets, otherwise CSE and the simplifier will fight each
// other pointlessly.
bool should_extract(const BaseExprNode *ep, bool lift_all) {
    switch (ep->node_type) {
    case IRNodeType::IntImm:
    case IRNodeType::UIntImm:
    case IRNodeType::FloatImm:
    case IRNodeType::StringImm:
    case IRNodeType::Variable:
        return false;
    case IRNodeType::Broadcast:
        return lift_all ? !is_const_node(ep) : should_extract(((const Broadcast *)(ep))->value.get(), false);
    case IRNodeType::Cast:
        return lift_all ? !is_const_node(ep) : should_extract(((const Cast *)(ep))->value.get(), false);
    case IRNodeType::Ramp: {
        const auto *r = (const Ramp *)(ep);
        if (lift_all) {
            return !(is_const_node(r->base.get()) && is_const_node(r->stride.get()));
        }
        return !is_const_node(r->stride.get());
    }
    case IRNodeType::Add: {
        if (lift_all) {
            return true;
        }
        const auto *a = (const Add *)(ep);
        return !(is_const_node(a->a.get()) || is_const_node(a->b.get()));
    }
    case IRNodeType::Sub: {
        if (lift_all) {
            return true;
        }
        const auto *a = (const Sub *)(ep);
        return !(is_const_node(a->a.get()) || is_const_node(a->b.get()));
    }
    case IRNodeType::Mul: {
        if (lift_all) {
            return true;
        }
        const auto *a = (const Mul *)(ep);
        return !(is_const_node(a->a.get()) || is_const_node(a->b.get()));
    }
    case IRNodeType::Div: {
        if (lift_all) {
            return true;
        }
        const auto *a = (const Div *)(ep);
        return !(is_const_node(a->a.get()) || is_const_node(a->b.get()));
    }
    default:
        return true;
    }
}

// Flat open-addressed hash map from non-null BaseExprNode* -> int.
// Uses inline small storage for small expressions (zero heap allocations) and
// avoids refcount traffic since GVN and the input Expr keep all keys alive.
class PtrIntMap {
    struct Slot {
        const BaseExprNode *key = nullptr;
        int val = 0;
    };
    static constexpr size_t kInlineCap = 16;
    Slot inline_slots[kInlineCap] = {};
    vector<Slot> heap_slots;
    Slot *slots = inline_slots;
    size_t mask = kInlineCap - 1;
    size_t count = 0;

    static HALIDE_ALWAYS_INLINE size_t hash_ptr(const BaseExprNode *p) {
        uint64_t x = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(p)) >> 4;
        x ^= x >> 30;
        x *= 0xbf58476d1ce4e5b9ULL;
        x ^= x >> 27;
        return static_cast<size_t>(x);
    }

    void grow() {
        const size_t old_cap = mask + 1;
        const size_t new_cap = old_cap * 2;
        const size_t new_mask = new_cap - 1;
        vector<Slot> new_table(new_cap);
        for (size_t i = 0; i < old_cap; i++) {
            if (const BaseExprNode *k = slots[i].key) {
                size_t idx = hash_ptr(k) & new_mask;
                while (new_table[idx].key != nullptr) {
                    idx = (idx + 1) & new_mask;
                }
                new_table[idx] = slots[i];
            }
        }
        heap_slots = std::move(new_table);
        slots = heap_slots.data();
        mask = new_mask;
    }

public:
    void swap(PtrIntMap &other) noexcept {
        const bool this_inline = (slots == inline_slots);
        const bool other_inline = (other.slots == other.inline_slots);
        heap_slots.swap(other.heap_slots);
        if (this_inline && other_inline) {
            for (size_t i = 0; i < kInlineCap; i++) {
                std::swap(inline_slots[i], other.inline_slots[i]);
            }
        } else if (other_inline) {
            std::copy_n(other.inline_slots, kInlineCap, inline_slots);
        } else if (this_inline) {
            std::copy_n(inline_slots, kInlineCap, other.inline_slots);
        }
        slots = other_inline ? inline_slots : heap_slots.data();
        other.slots = this_inline ? other.inline_slots : other.heap_slots.data();
        std::swap(mask, other.mask);
        std::swap(count, other.count);
    }

    HALIDE_ALWAYS_INLINE const int *find(const BaseExprNode *k) const {
        size_t idx = hash_ptr(k) & mask;
        while (true) {
            const Slot &s = slots[idx];
            if (s.key == nullptr) {
                return nullptr;
            }
            if (s.key == k) {
                return &s.val;
            }
            idx = (idx + 1) & mask;
        }
    }

    HALIDE_ALWAYS_INLINE void insert_or_assign(const BaseExprNode *k, int v) {
        if ((count + 1) * 10 > (mask + 1) * 7) {
            grow();
        }
        size_t idx = hash_ptr(k) & mask;
        while (true) {
            Slot &s = slots[idx];
            if (s.key == nullptr) {
                s.key = k;
                s.val = v;
                count++;
                return;
            }
            if (s.key == k) {
                s.val = v;
                return;
            }
            idx = (idx + 1) & mask;
        }
    }
};

// Shallow equality test for two Expr nodes whose child Exprs have already been
// canonicalized by GVN. Because equal children already share the exact same
// BaseExprNode*, checking direct child pointer equality is equivalent to
// graph_equal without allocating the 2 KB graph_equal cache on every hit.
HALIDE_NEVER_INLINE
bool gvn_shallow_equal_slow(const BaseExprNode *a, const BaseExprNode *b) {
    if (a->type.handle_type() || b->type.handle_type()) {
        return graph_equal(*a, *b);
    }
    if (a->type != b->type) {
        return false;
    }
    switch (a->node_type) {
    case IRNodeType::IntImm:
        return ((const IntImm *)a)->value == ((const IntImm *)b)->value;
    case IRNodeType::UIntImm:
        return ((const UIntImm *)a)->value == ((const UIntImm *)b)->value;
    case IRNodeType::FloatImm:
        return graph_equal(*a, *b);
    case IRNodeType::StringImm:
        return ((const StringImm *)a)->value == ((const StringImm *)b)->value;
    case IRNodeType::Variable:
        return ((const Variable *)a)->name == ((const Variable *)b)->name;
    case IRNodeType::Broadcast:
        return ((const Broadcast *)a)->value.same_as(((const Broadcast *)b)->value);
    case IRNodeType::Cast:
        return ((const Cast *)a)->value.same_as(((const Cast *)b)->value);
    case IRNodeType::Reinterpret:
        return ((const Reinterpret *)a)->value.same_as(((const Reinterpret *)b)->value);
    case IRNodeType::Not:
        return ((const Not *)a)->a.same_as(((const Not *)b)->a);
#define HALIDE_GVN_CHECK_BIN(T)                              \
    case IRNodeType::T: {                                    \
        const auto *ba = (const T *)a;                       \
        const auto *bb = (const T *)b;                       \
        return ba->a.same_as(bb->a) && ba->b.same_as(bb->b); \
    }
        HALIDE_GVN_CHECK_BIN(Add)
        HALIDE_GVN_CHECK_BIN(Sub)
        HALIDE_GVN_CHECK_BIN(Mod)
        HALIDE_GVN_CHECK_BIN(Mul)
        HALIDE_GVN_CHECK_BIN(Div)
        HALIDE_GVN_CHECK_BIN(Min)
        HALIDE_GVN_CHECK_BIN(Max)
        HALIDE_GVN_CHECK_BIN(EQ)
        HALIDE_GVN_CHECK_BIN(NE)
        HALIDE_GVN_CHECK_BIN(LT)
        HALIDE_GVN_CHECK_BIN(LE)
        HALIDE_GVN_CHECK_BIN(GT)
        HALIDE_GVN_CHECK_BIN(GE)
        HALIDE_GVN_CHECK_BIN(And)
        HALIDE_GVN_CHECK_BIN(Or)
#undef HALIDE_GVN_CHECK_BIN
    case IRNodeType::Select: {
        const auto *sa = (const Select *)a;
        const auto *sb = (const Select *)b;
        return sa->condition.same_as(sb->condition) &&
               sa->true_value.same_as(sb->true_value) &&
               sa->false_value.same_as(sb->false_value);
    }
    case IRNodeType::Ramp: {
        const auto *ra = (const Ramp *)a;
        const auto *rb = (const Ramp *)b;
        return ra->stride.same_as(rb->stride) && ra->base.same_as(rb->base);
    }
    case IRNodeType::Load: {
        const auto *la = (const Load *)a;
        const auto *lb = (const Load *)b;
        return la->is_streaming == lb->is_streaming &&
               la->alignment == lb->alignment &&
               la->index.same_as(lb->index) &&
               la->predicate.same_as(lb->predicate) &&
               la->name == lb->name;
    }
    case IRNodeType::Call: {
        const auto *ca = (const Call *)a;
        const auto *cb = (const Call *)b;
        if (ca->call_type != cb->call_type ||
            ca->value_index != cb->value_index ||
            ca->intrinsic_op != cb->intrinsic_op ||
            ca->args.size() != cb->args.size() ||
            ca->name != cb->name) {
            return false;
        }
        for (size_t i = 0; i < ca->args.size(); i++) {
            if (!ca->args[i].same_as(cb->args[i])) {
                return false;
            }
        }
        return true;
    }
    case IRNodeType::Let: {
        const auto *la = (const Let *)a;
        const auto *lb = (const Let *)b;
        return la->value.same_as(lb->value) &&
               la->body.same_as(lb->body) &&
               la->name == lb->name;
    }
    case IRNodeType::Shuffle: {
        const auto *sa = (const Shuffle *)a;
        const auto *sb = (const Shuffle *)b;
        if (sa->vectors.size() != sb->vectors.size() || sa->indices != sb->indices) {
            return false;
        }
        for (size_t i = 0; i < sa->vectors.size(); i++) {
            if (!sa->vectors[i].same_as(sb->vectors[i])) {
                return false;
            }
        }
        return true;
    }
    case IRNodeType::VectorReduce: {
        const auto *va = (const VectorReduce *)a;
        const auto *vb = (const VectorReduce *)b;
        return va->op == vb->op && va->value.same_as(vb->value);
    }
    default:
        return graph_equal(*a, *b);
    }
}

HALIDE_ALWAYS_INLINE
bool gvn_shallow_equal(const BaseExprNode *a, const BaseExprNode *b) {
    if (a == b) {
        return true;
    }
    if (a->hash != b->hash) {
        return false;
    }
    return gvn_shallow_equal_slow(a, b);
}

// A global-value-numbering of expressions. Fuses RemoveLets directly into GVN
// so expressions without Lets need only one traversal, returns canonical form
// of the Expr, and writes out a global value numbering as a side-effect.
// Dispatches directly on IRNodeType and returns integer entry indices rather
// than inheriting IRMutator, avoiding virtual dispatch and atomic refcount
// traffic on unchanged subtrees.
class GVN {
public:
    struct Entry {
        // Non-owning pointer kept alive by `e_in` (for original nodes) or
        // `owned_nodes` (for newly reconstructed nodes). Keeping Entry as a
        // trivially destructible 16-byte POD avoids atomic refcount churn on
        // every node visited by GVN.
        const BaseExprNode *expr = nullptr;
        int last_child = -1;
        // -2 = non-extractable and contains no extractable descendant;
        // -1 = non-extractable itself, but has an extractable descendant;
        // >= 0 = extractable with this use count.
        int use_count = -2;
        HALIDE_ALWAYS_INLINE bool has_extractable() const {
            return use_count >= -1;
        }
    };

    static constexpr size_t kInlineEntriesCap = 16;
    Entry inline_entries[kInlineEntriesCap];
    vector<Entry> heap_entries;
    Entry *entries = inline_entries;
    size_t entries_size = 0;
    size_t entries_cap = kInlineEntriesCap;

    // Owns any newly constructed IR nodes not already owned by `e_in`.
    vector<Expr> owned_nodes;

    PtrIntMap shallow_numbering, output_numbering;
    Scope<int> let_scope;

    // Single flat open-addressed hash table keyed by (last_child, expr.hash())
    // replacing per-Entry `uses` maps and `leaves` map.
    static constexpr size_t kInlineTableCap = 16;
    int inline_expr_table[kInlineTableCap];
    vector<int> heap_expr_table;
    int *expr_table = inline_expr_table;
    size_t expr_table_mask = kInlineTableCap - 1;

    // Track any existing 't<digit>...' variable names seen during GVN so we
    // don't need a separate IRGraphVisitor pass to avoid name collisions.
    std::set<string> existing_t_vars;

    bool lift_all = false;
    bool has_shared_extractable = false;

    explicit GVN(bool lift_all)
        : lift_all(lift_all) {
        for (int &slot : inline_expr_table) {
            slot = -1;
        }
    }

    string make_unique_name() const {
        string name;
        do {
            name = unique_name('t');
        } while (!existing_t_vars.empty() && existing_t_vars.count(name));
        return name;
    }

    const BaseExprNode *run(const BaseExprNode *root_ep) {
        if (!root_ep) {
            return nullptr;
        }
        const int root = visit_node(root_ep);
        return root >= 0 ? entries[root].expr : nullptr;
    }

private:
    HALIDE_NEVER_INLINE void push_entry_slow(const BaseExprNode *ep, int lc, int init_use_count) {
        if (entries_size == entries_cap) {
            const size_t new_cap = entries_cap * 2;
            if (entries == inline_entries) {
                heap_entries.reserve(new_cap);
                heap_entries.assign(inline_entries, inline_entries + entries_size);
            } else {
                heap_entries.reserve(new_cap);
            }
            entries_cap = heap_entries.capacity();
            entries = heap_entries.data();
        }
        heap_entries.push_back(Entry{ep, lc, init_use_count});
        entries = heap_entries.data();
        entries_size = heap_entries.size();
        entries_cap = heap_entries.capacity();
    }

    HALIDE_ALWAYS_INLINE void push_entry(const BaseExprNode *ep, int lc, int init_use_count) {
        if (entries == inline_entries && entries_size < kInlineEntriesCap) {
            inline_entries[entries_size++] = Entry{ep, lc, init_use_count};
            return;
        }
        push_entry_slow(ep, lc, init_use_count);
    }

    static HALIDE_ALWAYS_INLINE size_t hash_gvn_key(int last_child, uint32_t node_hash) {
        uint64_t h = (static_cast<uint64_t>(static_cast<uint32_t>(last_child)) << 32) | node_hash;
        h ^= h >> 30;
        h *= 0xbf58476d1ce4e5b9ULL;
        h ^= h >> 27;
        return static_cast<size_t>(h);
    }

    void grow_expr_table() {
        const size_t old_cap = expr_table_mask + 1;
        const size_t new_cap = old_cap * 2;
        const size_t new_mask = new_cap - 1;
        vector<int> new_table(new_cap, -1);
        for (size_t i = 0; i < old_cap; i++) {
            const int idx = expr_table[i];
            if (idx >= 0) {
                size_t pos = hash_gvn_key(entries[idx].last_child, entries[idx].expr->hash) & new_mask;
                while (new_table[pos] >= 0) {
                    pos = (pos + 1) & new_mask;
                }
                new_table[pos] = idx;
            }
        }
        heap_expr_table = std::move(new_table);
        expr_table = heap_expr_table.data();
        expr_table_mask = new_mask;
    }

    HALIDE_ALWAYS_INLINE const BaseExprNode *entry_ptr(int idx) const {
        return idx >= 0 ? entries[idx].expr : nullptr;
    }

    HALIDE_ALWAYS_INLINE Expr entry_expr(int idx) const {
        return idx >= 0 ? Expr(entries[idx].expr) : Expr();
    }

    HALIDE_ALWAYS_INLINE bool entry_has_ext(int idx) const {
        return idx >= 0 && entries[idx].has_extractable();
    }

    HALIDE_NEVER_INLINE int visit_let(const Let *op) {
        const int val_num = visit_node(op->value.get());
        // Invalidate cached pointer->number mappings across the Let
        // boundary so shadowed names never alias outer nodes.
        PtrIntMap saved_shallow;
        saved_shallow.swap(shallow_numbering);
        ScopedBinding<int> bind(let_scope, op->name, val_num);
        const int body_num = visit_node(op->body.get());
        saved_shallow.swap(shallow_numbering);
        shallow_numbering.insert_or_assign(op, body_num);
        return body_num;
    }

    HALIDE_NEVER_INLINE const BaseExprNode *visit_call(const Call *op, int &last_child,
                                                       bool &child_has_ext, Expr &owned_new_e) {
        const size_t n = op->args.size();
        if (n == 0) {
            return op;
        }
        int small_nums[8];
        vector<int> heap_nums;
        int *nums = small_nums;
        if (n > 8) {
            heap_nums.resize(n);
            nums = heap_nums.data();
        }
        for (size_t i = 0; i < n; i++) {
            nums[i] = visit_node(op->args[i].get());
        }
        last_child = nums[n - 1];
        bool changed = false;
        for (size_t i = 0; i < n; i++) {
            if (entry_has_ext(nums[i])) {
                child_has_ext = true;
            }
            if (entry_ptr(nums[i]) != op->args[i].get()) {
                changed = true;
            }
        }
        if (changed) {
            vector<Expr> new_args(n);
            for (size_t i = 0; i < n; i++) {
                new_args[i] = entry_expr(nums[i]);
            }
            owned_new_e = op->with(new_args);
            return owned_new_e.get();
        }
        return op;
    }

    HALIDE_NEVER_INLINE const BaseExprNode *visit_shuffle(const Shuffle *op, int &last_child,
                                                          bool &child_has_ext, Expr &owned_new_e) {
        const size_t n = op->vectors.size();
        if (n == 0) {
            return op;
        }
        int small_nums[8];
        vector<int> heap_nums;
        int *nums = small_nums;
        if (n > 8) {
            heap_nums.resize(n);
            nums = heap_nums.data();
        }
        for (size_t i = 0; i < n; i++) {
            nums[i] = visit_node(op->vectors[i].get());
        }
        last_child = nums[n - 1];
        bool changed = false;
        for (size_t i = 0; i < n; i++) {
            if (entry_has_ext(nums[i])) {
                child_has_ext = true;
            }
            if (entry_ptr(nums[i]) != op->vectors[i].get()) {
                changed = true;
            }
        }
        if (changed) {
            vector<Expr> new_vecs(n);
            for (size_t i = 0; i < n; i++) {
                new_vecs[i] = entry_expr(nums[i]);
            }
            owned_new_e = Shuffle::make(new_vecs, op->indices);
            return owned_new_e.get();
        }
        return op;
    }

    HALIDE_NEVER_INLINE Expr rebuild_binop(IRNodeType nt, int na, int nb) {
        Expr a = entry_expr(na);
        Expr b = entry_expr(nb);
        switch (nt) {
#define HALIDE_GVN_MAKE_BIN(T) \
    case IRNodeType::T:        \
        return T::make(std::move(a), std::move(b));
            HALIDE_GVN_MAKE_BIN(Add)
            HALIDE_GVN_MAKE_BIN(Sub)
            HALIDE_GVN_MAKE_BIN(Mod)
            HALIDE_GVN_MAKE_BIN(Mul)
            HALIDE_GVN_MAKE_BIN(Div)
            HALIDE_GVN_MAKE_BIN(Min)
            HALIDE_GVN_MAKE_BIN(Max)
            HALIDE_GVN_MAKE_BIN(EQ)
            HALIDE_GVN_MAKE_BIN(NE)
            HALIDE_GVN_MAKE_BIN(LT)
            HALIDE_GVN_MAKE_BIN(LE)
            HALIDE_GVN_MAKE_BIN(GT)
            HALIDE_GVN_MAKE_BIN(GE)
            HALIDE_GVN_MAKE_BIN(And)
            HALIDE_GVN_MAKE_BIN(Or)
#undef HALIDE_GVN_MAKE_BIN
        default:
            unknown_node_type_error(nt);
        }
    }

    int visit_node(const BaseExprNode *ep) {
        if (!ep) {
            return -1;
        }

        // Early out if we've already seen this exact Expr in the current Let scope.
        if (const int *found = shallow_numbering.find(ep)) {
            const int num = *found;
            if (entries[num].has_extractable()) {
                has_shared_extractable = true;
            }
            return num;
        }

        // Inline Let elimination directly inside GVN (fusing RemoveLets).
        if (ep->node_type == IRNodeType::Let) {
            return visit_let((const Let *)(ep));
        }

        int last_child = -1;
        bool child_has_ext = false;
        Expr owned_new_e;
        const BaseExprNode *new_ep = ep;
        const BaseExprNode *bin_a = nullptr;
        const BaseExprNode *bin_b = nullptr;

        switch (ep->node_type) {
        case IRNodeType::IntImm:
        case IRNodeType::UIntImm:
        case IRNodeType::FloatImm:
        case IRNodeType::StringImm:
            break;
        case IRNodeType::Variable: {
            const Variable *op = (const Variable *)(ep);
            if (let_scope.size() != 0) {
                if (const int *bound = let_scope.find(op->name)) {
                    const int num = *bound;
                    if (entries[num].has_extractable()) {
                        has_shared_extractable = true;
                    }
                    shallow_numbering.insert_or_assign(ep, num);
                    return num;
                }
            }
            if (op->name.size() > 1 &&
                op->name[0] == 't' &&
                isdigit(static_cast<unsigned char>(op->name[1]))) {
                existing_t_vars.insert(op->name);
            }
            break;
        }
        case IRNodeType::Broadcast: {
            const auto *op = (const Broadcast *)(ep);
            const int nv = visit_node(op->value.get());
            last_child = nv;
            child_has_ext = entry_has_ext(nv);
            if (entry_ptr(nv) != op->value.get()) {
                owned_new_e = Broadcast::make(entry_expr(nv), op->lanes);
                new_ep = owned_new_e.get();
            }
            break;
        }
        case IRNodeType::Cast: {
            const auto *op = (const Cast *)(ep);
            const int nv = visit_node(op->value.get());
            last_child = nv;
            child_has_ext = entry_has_ext(nv);
            if (entry_ptr(nv) != op->value.get()) {
                owned_new_e = Cast::make(op->type, entry_expr(nv));
                new_ep = owned_new_e.get();
            }
            break;
        }
        case IRNodeType::Reinterpret: {
            const auto *op = (const Reinterpret *)(ep);
            const int nv = visit_node(op->value.get());
            last_child = nv;
            child_has_ext = entry_has_ext(nv);
            if (entry_ptr(nv) != op->value.get()) {
                owned_new_e = Reinterpret::make(op->type, entry_expr(nv));
                new_ep = owned_new_e.get();
            }
            break;
        }
        case IRNodeType::Not: {
            const auto *op = (const Not *)(ep);
            const int na = visit_node(op->a.get());
            last_child = na;
            child_has_ext = entry_has_ext(na);
            if (entry_ptr(na) != op->a.get()) {
                owned_new_e = Not::make(entry_expr(na));
                new_ep = owned_new_e.get();
            }
            break;
        }
#define HALIDE_GVN_EXTRACT_BIN(T)         \
    case IRNodeType::T: {                 \
        const auto *op = (const T *)(ep); \
        bin_a = op->a.get();              \
        bin_b = op->b.get();              \
        goto visit_binary;                \
    }
            HALIDE_GVN_EXTRACT_BIN(Add)
            HALIDE_GVN_EXTRACT_BIN(Sub)
            HALIDE_GVN_EXTRACT_BIN(Mod)
            HALIDE_GVN_EXTRACT_BIN(Mul)
            HALIDE_GVN_EXTRACT_BIN(Div)
            HALIDE_GVN_EXTRACT_BIN(Min)
            HALIDE_GVN_EXTRACT_BIN(Max)
            HALIDE_GVN_EXTRACT_BIN(EQ)
            HALIDE_GVN_EXTRACT_BIN(NE)
            HALIDE_GVN_EXTRACT_BIN(LT)
            HALIDE_GVN_EXTRACT_BIN(LE)
            HALIDE_GVN_EXTRACT_BIN(GT)
            HALIDE_GVN_EXTRACT_BIN(GE)
            HALIDE_GVN_EXTRACT_BIN(And)
            HALIDE_GVN_EXTRACT_BIN(Or)
#undef HALIDE_GVN_EXTRACT_BIN
        case IRNodeType::Select: {
            const auto *op = (const Select *)(ep);
            const int nc = visit_node(op->condition.get());
            const int nt = visit_node(op->true_value.get());
            const int nf = visit_node(op->false_value.get());
            last_child = nf;
            child_has_ext = entry_has_ext(nc) || entry_has_ext(nt) || entry_has_ext(nf);
            if (entry_ptr(nc) != op->condition.get() ||
                entry_ptr(nt) != op->true_value.get() ||
                entry_ptr(nf) != op->false_value.get()) {
                owned_new_e = Select::make(entry_expr(nc), entry_expr(nt), entry_expr(nf));
                new_ep = owned_new_e.get();
            }
            break;
        }
        case IRNodeType::Load: {
            const auto *op = (const Load *)(ep);
            const int np = visit_node(op->predicate.get());
            const int ni = visit_node(op->index.get());
            last_child = ni;
            child_has_ext = entry_has_ext(np) || entry_has_ext(ni);
            if (entry_ptr(np) != op->predicate.get() ||
                entry_ptr(ni) != op->index.get()) {
                owned_new_e = op->with(entry_expr(ni), entry_expr(np), op->alignment);
                new_ep = owned_new_e.get();
            }
            break;
        }
        case IRNodeType::Ramp: {
            const auto *op = (const Ramp *)(ep);
            const int nb = visit_node(op->base.get());
            const int ns = visit_node(op->stride.get());
            last_child = ns;
            child_has_ext = entry_has_ext(nb) || entry_has_ext(ns);
            if (entry_ptr(nb) != op->base.get() ||
                entry_ptr(ns) != op->stride.get()) {
                owned_new_e = Ramp::make(entry_expr(nb), entry_expr(ns), op->lanes);
                new_ep = owned_new_e.get();
            }
            break;
        }
        case IRNodeType::Call:
            new_ep = visit_call((const Call *)(ep), last_child, child_has_ext, owned_new_e);
            break;
        case IRNodeType::Shuffle:
            new_ep = visit_shuffle((const Shuffle *)(ep), last_child, child_has_ext, owned_new_e);
            break;
        case IRNodeType::VectorReduce: {
            const auto *op = (const VectorReduce *)(ep);
            const int nv = visit_node(op->value.get());
            last_child = nv;
            child_has_ext = entry_has_ext(nv);
            if (entry_ptr(nv) != op->value.get()) {
                owned_new_e = VectorReduce::make(op->op, entry_expr(nv), op->type.lanes());
                new_ep = owned_new_e.get();
            }
            break;
        }
        default:
            unknown_node_type_error(ep->node_type);
        }

        if (false) {
        visit_binary:
            const int na = visit_node(bin_a);
            const int nb = visit_node(bin_b);
            last_child = nb;
            child_has_ext = entry_has_ext(na) || entry_has_ext(nb);
            if (entry_ptr(na) != bin_a || entry_ptr(nb) != bin_b) {
                owned_new_e = rebuild_binop(ep->node_type, na, nb);
                new_ep = owned_new_e.get();
            }
        }

        const uint32_t new_hash = new_ep->hash;

        if ((entries_size + 1) * 10 > (expr_table_mask + 1) * 7) {
            grow_expr_table();
        }
        size_t pos = hash_gvn_key(last_child, new_hash) & expr_table_mask;
        int matched = -1;
        while (true) {
            const int idx = expr_table[pos];
            if (idx < 0) {
                break;
            }
            if (entries[idx].last_child == last_child &&
                gvn_shallow_equal(entries[idx].expr, new_ep)) {
                matched = idx;
                break;
            }
            pos = (pos + 1) & expr_table_mask;
        }

        int result_num;
        if (matched < 0) {
            // This is a never-before-seen Expr
            const bool ext = should_extract(new_ep, lift_all);
            const int init_use_count = ext ? 0 : (child_has_ext ? -1 : -2);
            result_num = (int)entries_size;
            expr_table[pos] = result_num;
            if (owned_new_e.defined()) {
                owned_nodes.push_back(std::move(owned_new_e));
            }
            push_entry(new_ep, last_child, init_use_count);
            if (ext) {
                output_numbering.insert_or_assign(new_ep, result_num);
            }
        } else {
            // This child already has a syntactically-equal parent
            result_num = matched;
            if (entries[result_num].has_extractable()) {
                has_shared_extractable = true;
            }
        }

        // Memorize this numbering for the old form of this Expr
        shallow_numbering.insert_or_assign(ep, result_num);
        return result_num;
    }
};

/** Fill in the use counts in a global value numbering directly without
 * IRGraphVisitor virtual dispatch or a separate visited hash set: an
 * extractable node's children are traversed only on its first visit
 * (when use_count transitions 0 -> 1). */
void compute_use_counts(GVN &gvn, const BaseExprNode *ep) {
    if (!ep) {
        return;
    }
    if (const int *idx = gvn.output_numbering.find(ep)) {
        if (++gvn.entries[*idx].use_count > 1) {
            return;
        }
    }
    switch (ep->node_type) {
    case IRNodeType::IntImm:
    case IRNodeType::UIntImm:
    case IRNodeType::FloatImm:
    case IRNodeType::StringImm:
    case IRNodeType::Variable:
        return;
    case IRNodeType::Broadcast:
        compute_use_counts(gvn, ((const Broadcast *)(ep))->value.get());
        return;
    case IRNodeType::Cast:
        compute_use_counts(gvn, ((const Cast *)(ep))->value.get());
        return;
    case IRNodeType::Reinterpret:
        compute_use_counts(gvn, ((const Reinterpret *)(ep))->value.get());
        return;
    case IRNodeType::Not:
        compute_use_counts(gvn, ((const Not *)(ep))->a.get());
        return;
#define HALIDE_CSE_COUNT_BIN(T)               \
    case IRNodeType::T: {                     \
        const auto *op = (const T *)(ep);     \
        compute_use_counts(gvn, op->a.get()); \
        compute_use_counts(gvn, op->b.get()); \
        return;                               \
    }
        HALIDE_CSE_COUNT_BIN(Add)
        HALIDE_CSE_COUNT_BIN(Sub)
        HALIDE_CSE_COUNT_BIN(Mod)
        HALIDE_CSE_COUNT_BIN(Mul)
        HALIDE_CSE_COUNT_BIN(Div)
        HALIDE_CSE_COUNT_BIN(Min)
        HALIDE_CSE_COUNT_BIN(Max)
        HALIDE_CSE_COUNT_BIN(EQ)
        HALIDE_CSE_COUNT_BIN(NE)
        HALIDE_CSE_COUNT_BIN(LT)
        HALIDE_CSE_COUNT_BIN(LE)
        HALIDE_CSE_COUNT_BIN(GT)
        HALIDE_CSE_COUNT_BIN(GE)
        HALIDE_CSE_COUNT_BIN(And)
        HALIDE_CSE_COUNT_BIN(Or)
#undef HALIDE_CSE_COUNT_BIN
    case IRNodeType::Select: {
        const auto *op = (const Select *)(ep);
        compute_use_counts(gvn, op->condition.get());
        compute_use_counts(gvn, op->true_value.get());
        compute_use_counts(gvn, op->false_value.get());
        return;
    }
    case IRNodeType::Load: {
        const auto *op = (const Load *)(ep);
        compute_use_counts(gvn, op->predicate.get());
        compute_use_counts(gvn, op->index.get());
        return;
    }
    case IRNodeType::Ramp: {
        const auto *op = (const Ramp *)(ep);
        compute_use_counts(gvn, op->base.get());
        compute_use_counts(gvn, op->stride.get());
        return;
    }
    case IRNodeType::Call: {
        const auto *op = (const Call *)(ep);
        for (const Expr &arg : op->args) {
            compute_use_counts(gvn, arg.get());
        }
        return;
    }
    case IRNodeType::Let: {
        const auto *op = (const Let *)(ep);
        compute_use_counts(gvn, op->value.get());
        compute_use_counts(gvn, op->body.get());
        return;
    }
    case IRNodeType::Shuffle: {
        const auto *op = (const Shuffle *)(ep);
        for (const Expr &v : op->vectors) {
            compute_use_counts(gvn, v.get());
        }
        return;
    }
    case IRNodeType::VectorReduce:
        compute_use_counts(gvn, ((const VectorReduce *)(ep))->value.get());
        return;
    default:
        unknown_node_type_error(ep->node_type);
    }
}

// Flat open-addressed hash map from non-null BaseExprNode* -> BaseExprNode*
// with backward-shift erase and inline storage for small DAGs.
class PtrNodeMap {
    struct Slot {
        const BaseExprNode *key = nullptr;
        const BaseExprNode *val = nullptr;
    };
    static constexpr size_t kInlineCap = 16;
    Slot inline_slots[kInlineCap] = {};
    vector<Slot> heap_slots;
    Slot *slots = inline_slots;
    size_t mask = kInlineCap - 1;
    size_t count = 0;

    static HALIDE_ALWAYS_INLINE size_t hash_ptr(const BaseExprNode *p) {
        uint64_t x = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(p)) >> 4;
        x ^= x >> 30;
        x *= 0xbf58476d1ce4e5b9ULL;
        x ^= x >> 27;
        return static_cast<size_t>(x);
    }

    void rehash(size_t new_cap) {
        const size_t old_cap = mask + 1;
        const size_t new_mask = new_cap - 1;
        vector<Slot> new_table(new_cap);
        for (size_t i = 0; i < old_cap; i++) {
            if (const BaseExprNode *k = slots[i].key) {
                size_t idx = hash_ptr(k) & new_mask;
                while (new_table[idx].key != nullptr) {
                    idx = (idx + 1) & new_mask;
                }
                new_table[idx] = slots[i];
            }
        }
        heap_slots = std::move(new_table);
        slots = heap_slots.data();
        mask = new_mask;
    }

public:
    void reserve(size_t expected) {
        size_t cap = kInlineCap;
        while (cap * 7 < expected * 10) {
            cap *= 2;
        }
        if (cap > mask + 1) {
            rehash(cap);
        }
    }

    HALIDE_ALWAYS_INLINE const BaseExprNode *find(const BaseExprNode *k) const {
        size_t idx = hash_ptr(k) & mask;
        while (true) {
            const Slot &s = slots[idx];
            if (s.key == nullptr) {
                return nullptr;
            }
            if (s.key == k) {
                return s.val;
            }
            idx = (idx + 1) & mask;
        }
    }

    HALIDE_ALWAYS_INLINE void insert_or_assign(const BaseExprNode *k, const BaseExprNode *v) {
        if ((count + 1) * 10 > (mask + 1) * 7) {
            rehash((mask + 1) * 2);
        }
        size_t idx = hash_ptr(k) & mask;
        while (true) {
            Slot &s = slots[idx];
            if (s.key == nullptr) {
                s.key = k;
                s.val = v;
                count++;
                return;
            }
            if (s.key == k) {
                s.val = v;
                return;
            }
            idx = (idx + 1) & mask;
        }
    }

    void erase(const BaseExprNode *k) {
        size_t idx = hash_ptr(k) & mask;
        while (true) {
            if (slots[idx].key == nullptr) {
                return;
            }
            if (slots[idx].key == k) {
                break;
            }
            idx = (idx + 1) & mask;
        }
        count--;
        size_t hole = idx;
        size_t cur = (hole + 1) & mask;
        while (slots[cur].key != nullptr) {
            const size_t home = hash_ptr(slots[cur].key) & mask;
            if (((hole - home) & mask) < ((cur - home) & mask)) {
                slots[hole] = slots[cur];
                hole = cur;
            }
            cur = (cur + 1) & mask;
        }
        slots[hole] = Slot{};
    }
};

/** Rebuild an expression using a map of replacements. Works on graphs without
 * exploding and avoids IRGraphMutator/IRMutator virtual dispatch and atomic
 * refcount traffic on unchanged subtrees. */
class Replacer {
    PtrNodeMap replacements;
    vector<Expr> owned_nodes;

    HALIDE_ALWAYS_INLINE const BaseExprNode *own(Expr e) {
        const BaseExprNode *p = e.get();
        owned_nodes.push_back(std::move(e));
        return p;
    }

    HALIDE_NEVER_INLINE const BaseExprNode *rebuild_binop(IRNodeType nt,
                                                          const BaseExprNode *a,
                                                          const BaseExprNode *b) {
        Expr ea(a), eb(b);
        switch (nt) {
#define HALIDE_REP_MAKE_BIN(T) \
    case IRNodeType::T:        \
        return own(T::make(std::move(ea), std::move(eb)));
            HALIDE_REP_MAKE_BIN(Add)
            HALIDE_REP_MAKE_BIN(Sub)
            HALIDE_REP_MAKE_BIN(Mod)
            HALIDE_REP_MAKE_BIN(Mul)
            HALIDE_REP_MAKE_BIN(Div)
            HALIDE_REP_MAKE_BIN(Min)
            HALIDE_REP_MAKE_BIN(Max)
            HALIDE_REP_MAKE_BIN(EQ)
            HALIDE_REP_MAKE_BIN(NE)
            HALIDE_REP_MAKE_BIN(LT)
            HALIDE_REP_MAKE_BIN(LE)
            HALIDE_REP_MAKE_BIN(GT)
            HALIDE_REP_MAKE_BIN(GE)
            HALIDE_REP_MAKE_BIN(And)
            HALIDE_REP_MAKE_BIN(Or)
#undef HALIDE_REP_MAKE_BIN
        default:
            unknown_node_type_error(nt);
        }
    }

    HALIDE_NEVER_INLINE const BaseExprNode *visit_call(const Call *op) {
        const size_t n = op->args.size();
        for (size_t i = 0; i < n; i++) {
            const BaseExprNode *orig = op->args[i].get();
            const BaseExprNode *na = visit_node(orig);
            if (na != orig) {
                vector<Expr> new_args;
                new_args.reserve(n);
                for (size_t j = 0; j < i; j++) {
                    new_args.push_back(op->args[j]);
                }
                new_args.emplace_back(na);
                for (size_t j = i + 1; j < n; j++) {
                    new_args.emplace_back(visit_node(op->args[j].get()));
                }
                return own(op->with(new_args));
            }
        }
        return op;
    }

    HALIDE_NEVER_INLINE const BaseExprNode *visit_shuffle(const Shuffle *op) {
        const size_t n = op->vectors.size();
        for (size_t i = 0; i < n; i++) {
            const BaseExprNode *orig = op->vectors[i].get();
            const BaseExprNode *nv = visit_node(orig);
            if (nv != orig) {
                vector<Expr> new_vecs;
                new_vecs.reserve(n);
                for (size_t j = 0; j < i; j++) {
                    new_vecs.push_back(op->vectors[j]);
                }
                new_vecs.emplace_back(nv);
                for (size_t j = i + 1; j < n; j++) {
                    new_vecs.emplace_back(visit_node(op->vectors[j].get()));
                }
                return own(Shuffle::make(new_vecs, op->indices));
            }
        }
        return op;
    }

    const BaseExprNode *visit_node(const BaseExprNode *ep) {
        if (!ep) {
            return nullptr;
        }
        // Leaves are never extracted as lets (should_extract is always false).
        if (ep->node_type <= IRNodeType::StringImm ||
            ep->node_type == IRNodeType::Variable) {
            return ep;
        }
        if (const BaseExprNode *found = replacements.find(ep)) {
            return found;
        }

        const BaseExprNode *res = ep;
        const BaseExprNode *bin_a = nullptr;
        const BaseExprNode *bin_b = nullptr;

        switch (ep->node_type) {
        case IRNodeType::Broadcast: {
            const auto *op = (const Broadcast *)(ep);
            const BaseExprNode *nv = visit_node(op->value.get());
            if (nv != op->value.get()) {
                res = own(Broadcast::make(Expr(nv), op->lanes));
            }
            break;
        }
        case IRNodeType::Cast: {
            const auto *op = (const Cast *)(ep);
            const BaseExprNode *nv = visit_node(op->value.get());
            if (nv != op->value.get()) {
                res = own(Cast::make(op->type, Expr(nv)));
            }
            break;
        }
        case IRNodeType::Reinterpret: {
            const auto *op = (const Reinterpret *)(ep);
            const BaseExprNode *nv = visit_node(op->value.get());
            if (nv != op->value.get()) {
                res = own(Reinterpret::make(op->type, Expr(nv)));
            }
            break;
        }
        case IRNodeType::Not: {
            const auto *op = (const Not *)(ep);
            const BaseExprNode *na = visit_node(op->a.get());
            if (na != op->a.get()) {
                res = own(Not::make(Expr(na)));
            }
            break;
        }
#define HALIDE_REP_EXTRACT_BIN(T)         \
    case IRNodeType::T: {                 \
        const auto *op = (const T *)(ep); \
        bin_a = op->a.get();              \
        bin_b = op->b.get();              \
        goto visit_binary;                \
    }
            HALIDE_REP_EXTRACT_BIN(Add)
            HALIDE_REP_EXTRACT_BIN(Sub)
            HALIDE_REP_EXTRACT_BIN(Mod)
            HALIDE_REP_EXTRACT_BIN(Mul)
            HALIDE_REP_EXTRACT_BIN(Div)
            HALIDE_REP_EXTRACT_BIN(Min)
            HALIDE_REP_EXTRACT_BIN(Max)
            HALIDE_REP_EXTRACT_BIN(EQ)
            HALIDE_REP_EXTRACT_BIN(NE)
            HALIDE_REP_EXTRACT_BIN(LT)
            HALIDE_REP_EXTRACT_BIN(LE)
            HALIDE_REP_EXTRACT_BIN(GT)
            HALIDE_REP_EXTRACT_BIN(GE)
            HALIDE_REP_EXTRACT_BIN(And)
            HALIDE_REP_EXTRACT_BIN(Or)
#undef HALIDE_REP_EXTRACT_BIN
        case IRNodeType::Select: {
            const auto *op = (const Select *)(ep);
            const BaseExprNode *nc = visit_node(op->condition.get());
            const BaseExprNode *nt = visit_node(op->true_value.get());
            const BaseExprNode *nf = visit_node(op->false_value.get());
            if (nc != op->condition.get() || nt != op->true_value.get() || nf != op->false_value.get()) {
                res = own(Select::make(Expr(nc), Expr(nt), Expr(nf)));
            }
            break;
        }
        case IRNodeType::Load: {
            const auto *op = (const Load *)(ep);
            const BaseExprNode *np = visit_node(op->predicate.get());
            const BaseExprNode *ni = visit_node(op->index.get());
            if (np != op->predicate.get() || ni != op->index.get()) {
                res = own(op->with(Expr(ni), Expr(np), op->alignment));
            }
            break;
        }
        case IRNodeType::Ramp: {
            const auto *op = (const Ramp *)(ep);
            const BaseExprNode *nb = visit_node(op->base.get());
            const BaseExprNode *ns = visit_node(op->stride.get());
            if (nb != op->base.get() || ns != op->stride.get()) {
                res = own(Ramp::make(Expr(nb), Expr(ns), op->lanes));
            }
            break;
        }
        case IRNodeType::Call:
            res = visit_call((const Call *)(ep));
            break;
        case IRNodeType::Let: {
            const auto *op = (const Let *)(ep);
            const BaseExprNode *nv = visit_node(op->value.get());
            const BaseExprNode *nb = visit_node(op->body.get());
            if (nv != op->value.get() || nb != op->body.get()) {
                res = own(op->with(Expr(nv), Expr(nb)));
            }
            break;
        }
        case IRNodeType::Shuffle:
            res = visit_shuffle((const Shuffle *)(ep));
            break;
        case IRNodeType::VectorReduce: {
            const auto *op = (const VectorReduce *)(ep);
            const BaseExprNode *nv = visit_node(op->value.get());
            if (nv != op->value.get()) {
                res = own(VectorReduce::make(op->op, Expr(nv), op->type.lanes()));
            }
            break;
        }
        default:
            unknown_node_type_error(ep->node_type);
        }

        if (false) {
        visit_binary:
            const BaseExprNode *na = visit_node(bin_a);
            const BaseExprNode *nb = visit_node(bin_b);
            if (na != bin_a || nb != bin_b) {
                res = rebuild_binop(ep->node_type, na, nb);
            }
        }

        if (ep->ref_count.atomic_get() != 1) {
            replacements.insert_or_assign(ep, res);
        }
        return res;
    }

public:
    Replacer() = default;

    void reserve(size_t n) {
        replacements.reserve(n);
    }

    void insert(const Expr &k, Expr v) {
        const BaseExprNode *vp = own(std::move(v));
        replacements.insert_or_assign(k.get(), vp);
    }

    void erase(const Expr &e) {
        replacements.erase(e.get());
    }

    Expr operator()(const Expr &e) {
        const BaseExprNode *res = visit_node(e.get());
        return res == e.get() ? e : Expr(res);
    }
};

class CSEEveryExprInStmt : public IRMutator {
protected:
    bool lift_all;
    using IRMutator::visit;

    Stmt visit(const Store *op) override {
        // It's important to do CSE jointly on the index and value in
        // a store to stop:
        // f[x] = f[x] + y
        // from turning into
        // f[x] = f[z] + y
        // due to the two equal x's indices being CSE'd differently due to the presence of y.
        Expr dummy = Call::make(Int(32), Call::bundle, {op->value, op->index}, Call::PureIntrinsic);
        dummy = common_subexpression_elimination(dummy, lift_all);
        vector<pair<string, Expr>> lets;
        dummy = peel_lets(dummy, &lets);
        const Call *bundle = Call::as_intrinsic(dummy, {Call::bundle});
        internal_assert(bundle && bundle->args.size() == 2);

        Expr value = bundle->args[0], index = bundle->args[1];

        if (lets.empty()) {
            return op->with(value, index, mutate(op->predicate), op->alignment);
        }

        // Figure out which ones are actually needed by the index

        auto add_all_vars_to_set = [&](const Expr &e, std::set<std::string> &s) {
            visit_with(e, [&](auto *, const Variable *var) {
                s.insert(var->name);
            });
        };

        std::set<string> index_lets;
        add_all_vars_to_set(index, index_lets);
        for (const auto &[var, val] : reverse_view(lets)) {
            if (index_lets.count(var)) {
                add_all_vars_to_set(val, index_lets);
            }
        }

        vector<pair<string, Expr>> deferred;
        for (const auto &[var, val] : reverse_view(lets)) {
            if (index_lets.count(var)) {
                deferred.emplace_back(var, val);
            } else {
                value = Let::make(var, val, value);
            }
        }

        Stmt s = op->with(value, index, mutate(op->predicate), op->alignment);

        for (const auto &[var, val] : deferred) {
            s = LetStmt::make(var, val, s);
        }
        return s;
    }

public:
    using IRMutator::mutate;

    Expr mutate(const Expr &e) override {
        return common_subexpression_elimination(e, lift_all);
    }

    CSEEveryExprInStmt(bool l)
        : lift_all(l) {
    }
};

}  // namespace

Expr common_subexpression_elimination(const Expr &e_in, bool lift_all) {
    // Early-out for trivial cases.
    if (!e_in.defined() || is_const_node(e_in.get()) || e_in.as<Variable>()) {
        return e_in;
    }

    debug(4) << "\n\n\nInput to CSE " << e_in << "\n";

    GVN gvn(lift_all);
    const BaseExprNode *canon = gvn.run(e_in.get());

    if (!gvn.has_shared_extractable) {
        return canon == e_in.get() ? e_in : Expr(canon);
    }

    compute_use_counts(gvn, canon);

    Expr e = (canon == e_in.get()) ? e_in : Expr(canon);
    debug(4) << "Canonical form without lets " << e << "\n";

    // Figure out which ones we'll pull out as lets and variables.
    vector<pair<string, Expr>> lets;
    for (size_t i = 0; i < gvn.entries_size; i++) {
        const auto &entry = gvn.entries[i];
        if (entry.use_count > 1) {
            string name = gvn.make_unique_name();
            lets.emplace_back(std::move(name), Expr(entry.expr));
        }
        debug(4) << i << ": " << Expr(entry.expr) << ", " << entry.use_count << "\n";
    }

    if (lets.empty()) {
        return e;
    }

    // Rebuild the expr to include references to the variables:
    Replacer replacer;
    replacer.reserve(lets.size() * 2);
    for (const auto &[var, value] : lets) {
        replacer.insert(value, Variable::make(value.type(), var));
    }
    e = replacer(e);

    debug(4) << "With variables " << e << "\n";

    // Wrap the final expr in the lets.
    for (const auto &[var, value] : reverse_view(lets)) {
        // Drop this variable as an acceptable replacement for this expr.
        replacer.erase(value);
        // Use containing lets in the value.
        e = Let::make(var, replacer(value), e);
    }

    debug(4) << "With lets: " << e << "\n";

    return e;
}

Stmt common_subexpression_elimination(const Stmt &s, bool lift_all) {
    return CSEEveryExprInStmt(lift_all)(s);
}

}  // namespace Internal
}  // namespace Halide
