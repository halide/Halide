#include <cstdint>
#include <utility>
#include <vector>

#include "IREquality.h"
#include "IRMutator.h"
#include "Scope.h"
#include "Substitute.h"

namespace Halide {
namespace Internal {

using std::map;
using std::string;
using std::vector;

namespace {

// Compact open-addressed map from non-null BaseExprNode* -> BaseExprNode*
// with inline storage for small DAGs (zero heap allocs when <= 16 nodes).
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
    bool empty() const {
        return count == 0;
    }

    void clear() {
        if (count == 0) {
            return;
        }
        const size_t cap = mask + 1;
        for (size_t i = 0; i < cap; i++) {
            slots[i].key = nullptr;
        }
        count = 0;
    }

    void swap(PtrNodeMap &other) noexcept {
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

    HALIDE_ALWAYS_INLINE const BaseExprNode *find(const BaseExprNode *k) const {
        if (count == 0) {
            return nullptr;
        }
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
};

HALIDE_NEVER_INLINE Expr make_binop(IRNodeType nt, Expr a, Expr b) {
    switch (nt) {
#define HALIDE_SUB_MAKE_BIN(T) \
    case IRNodeType::T:        \
        return T::make(std::move(a), std::move(b));
        HALIDE_SUB_MAKE_BIN(Add)
        HALIDE_SUB_MAKE_BIN(Sub)
        HALIDE_SUB_MAKE_BIN(Mod)
        HALIDE_SUB_MAKE_BIN(Mul)
        HALIDE_SUB_MAKE_BIN(Div)
        HALIDE_SUB_MAKE_BIN(Min)
        HALIDE_SUB_MAKE_BIN(Max)
        HALIDE_SUB_MAKE_BIN(EQ)
        HALIDE_SUB_MAKE_BIN(NE)
        HALIDE_SUB_MAKE_BIN(LT)
        HALIDE_SUB_MAKE_BIN(LE)
        HALIDE_SUB_MAKE_BIN(GT)
        HALIDE_SUB_MAKE_BIN(GE)
        HALIDE_SUB_MAKE_BIN(And)
        HALIDE_SUB_MAKE_BIN(Or)
#undef HALIDE_SUB_MAKE_BIN
    default:
        unknown_node_type_error(nt);
    }
}

// Fast single-variable tree substitution that returns an empty Expr()/Stmt()
// for unchanged subtrees, avoiding virtual dispatch and atomic refcount traffic
// on every untouched node. Requires replace.defined().
class SubstituteOne {
    const string &find;
    const Expr &replace;

    HALIDE_NEVER_INLINE Expr visit_let_expr(const Let *op) {
        struct Frame {
            const Let *op;
            Expr new_value;
        };
        vector<Frame> frames;
        Expr body;
        bool values_changed = false;
        bool shadowed = false;
        do {
            Expr new_value = visit_expr(op->value.get());
            if (new_value.defined()) {
                values_changed = true;
            }
            frames.push_back(Frame{op, std::move(new_value)});
            body = op->body;
            if (op->name == find) {
                shadowed = true;
                break;
            }
            op = body.as<Let>();
        } while (op);

        Expr new_body = shadowed ? Expr() : visit_expr(body.get());
        if (!values_changed && !new_body.defined()) {
            return Expr();
        }
        Expr result = new_body.defined() ? std::move(new_body) : std::move(body);
        for (const auto &frame : reverse_view(frames)) {
            result = Let::make(frame.op->name,
                               frame.new_value.defined() ? frame.new_value : frame.op->value,
                               std::move(result));
        }
        return result;
    }

    HALIDE_NEVER_INLINE Stmt visit_let_stmt(const LetStmt *op) {
        struct Frame {
            const LetStmt *op;
            Expr new_value;
        };
        vector<Frame> frames;
        Stmt body;
        bool values_changed = false;
        bool shadowed = false;
        do {
            Expr new_value = visit_expr(op->value.get());
            if (new_value.defined()) {
                values_changed = true;
            }
            frames.push_back(Frame{op, std::move(new_value)});
            body = op->body;
            if (op->name == find) {
                shadowed = true;
                break;
            }
            op = body.as<LetStmt>();
        } while (op);

        Stmt new_body = shadowed ? Stmt() : visit_stmt(body.get());
        if (!values_changed && !new_body.defined()) {
            return Stmt();
        }
        Stmt result = new_body.defined() ? std::move(new_body) : std::move(body);
        for (const auto &frame : reverse_view(frames)) {
            result = LetStmt::make(frame.op->name,
                                   frame.new_value.defined() ? frame.new_value : frame.op->value,
                                   std::move(result));
        }
        return result;
    }

    HALIDE_NEVER_INLINE bool mutate_vec(const vector<Expr> &old_exprs, vector<Expr> &out) {
        const size_t n = old_exprs.size();
        for (size_t i = 0; i < n; i++) {
            Expr ne = visit_expr(old_exprs[i].get());
            if (ne.defined()) {
                out.reserve(n);
                for (size_t j = 0; j < i; j++) {
                    out.push_back(old_exprs[j]);
                }
                out.push_back(std::move(ne));
                for (size_t j = i + 1; j < n; j++) {
                    Expr nj = visit_expr(old_exprs[j].get());
                    if (nj.defined()) {
                        out.push_back(std::move(nj));
                    } else {
                        out.push_back(old_exprs[j]);
                    }
                }
                return true;
            }
        }
        return false;
    }

    HALIDE_NEVER_INLINE bool mutate_region_lazy(const Region &old_bounds, Region &out) {
        const size_t n = old_bounds.size();
        for (size_t i = 0; i < n; i++) {
            Expr nmin = visit_expr(old_bounds[i].min.get());
            Expr next = visit_expr(old_bounds[i].extent.get());
            if (nmin.defined() || next.defined()) {
                out.reserve(n);
                for (size_t j = 0; j < i; j++) {
                    out.push_back(old_bounds[j]);
                }
                out.emplace_back(nmin.defined() ? std::move(nmin) : Expr(old_bounds[i].min),
                                 next.defined() ? std::move(next) : Expr(old_bounds[i].extent));
                for (size_t j = i + 1; j < n; j++) {
                    Expr jm = visit_expr(old_bounds[j].min.get());
                    Expr je = visit_expr(old_bounds[j].extent.get());
                    out.emplace_back(jm.defined() ? std::move(jm) : Expr(old_bounds[j].min),
                                     je.defined() ? std::move(je) : Expr(old_bounds[j].extent));
                }
                return true;
            }
        }
        return false;
    }

    HALIDE_NEVER_INLINE Expr visit_call(const Call *op) {
        vector<Expr> new_args;
        if (!mutate_vec(op->args, new_args)) {
            return Expr();
        }
        return op->with(new_args);
    }

    HALIDE_NEVER_INLINE Expr visit_shuffle(const Shuffle *op) {
        vector<Expr> new_vecs;
        if (!mutate_vec(op->vectors, new_vecs)) {
            return Expr();
        }
        return Shuffle::make(new_vecs, op->indices);
    }

public:
    SubstituteOne(const string &name, const Expr &replacement)
        : find(name), replace(replacement) {
    }

    Expr visit_expr(const BaseExprNode *ep) {
        if (!ep) {
            return Expr();
        }
        const BaseExprNode *bin_a = nullptr;
        const BaseExprNode *bin_b = nullptr;
        switch (ep->node_type) {
        case IRNodeType::IntImm:
        case IRNodeType::UIntImm:
        case IRNodeType::FloatImm:
        case IRNodeType::StringImm:
            return Expr();
        case IRNodeType::Variable: {
            const auto *v = (const Variable *)(ep);
            if (v->name == find && replace.get() != ep) {
                return replace;
            }
            return Expr();
        }
        case IRNodeType::Broadcast: {
            const auto *op = (const Broadcast *)(ep);
            Expr nv = visit_expr(op->value.get());
            if (!nv.defined()) {
                return Expr();
            }
            return Broadcast::make(std::move(nv), op->lanes);
        }
        case IRNodeType::Cast: {
            const auto *op = (const Cast *)(ep);
            Expr nv = visit_expr(op->value.get());
            if (!nv.defined()) {
                return Expr();
            }
            return Cast::make(op->type, std::move(nv));
        }
        case IRNodeType::Reinterpret: {
            const auto *op = (const Reinterpret *)(ep);
            Expr nv = visit_expr(op->value.get());
            if (!nv.defined()) {
                return Expr();
            }
            return Reinterpret::make(op->type, std::move(nv));
        }
        case IRNodeType::Not: {
            const auto *op = (const Not *)(ep);
            Expr na = visit_expr(op->a.get());
            if (!na.defined()) {
                return Expr();
            }
            return Not::make(std::move(na));
        }
#define HALIDE_SUB1_BIN(T)                \
    case IRNodeType::T: {                 \
        const auto *op = (const T *)(ep); \
        bin_a = op->a.get();              \
        bin_b = op->b.get();              \
        goto visit_binary;                \
    }
            HALIDE_SUB1_BIN(Add)
            HALIDE_SUB1_BIN(Sub)
            HALIDE_SUB1_BIN(Mod)
            HALIDE_SUB1_BIN(Mul)
            HALIDE_SUB1_BIN(Div)
            HALIDE_SUB1_BIN(Min)
            HALIDE_SUB1_BIN(Max)
            HALIDE_SUB1_BIN(EQ)
            HALIDE_SUB1_BIN(NE)
            HALIDE_SUB1_BIN(LT)
            HALIDE_SUB1_BIN(LE)
            HALIDE_SUB1_BIN(GT)
            HALIDE_SUB1_BIN(GE)
            HALIDE_SUB1_BIN(And)
            HALIDE_SUB1_BIN(Or)
#undef HALIDE_SUB1_BIN
        case IRNodeType::Select: {
            const auto *op = (const Select *)(ep);
            Expr nc = visit_expr(op->condition.get());
            Expr nt = visit_expr(op->true_value.get());
            Expr nf = visit_expr(op->false_value.get());
            if (!nc.defined() && !nt.defined() && !nf.defined()) {
                return Expr();
            }
            return Select::make(nc.defined() ? std::move(nc) : Expr(op->condition),
                                nt.defined() ? std::move(nt) : Expr(op->true_value),
                                nf.defined() ? std::move(nf) : Expr(op->false_value));
        }
        case IRNodeType::Load: {
            const auto *op = (const Load *)(ep);
            Expr np = visit_expr(op->predicate.get());
            Expr ni = visit_expr(op->index.get());
            if (!np.defined() && !ni.defined()) {
                return Expr();
            }
            return op->with(ni.defined() ? ni : op->index,
                            np.defined() ? np : op->predicate,
                            op->alignment);
        }
        case IRNodeType::Ramp: {
            const auto *op = (const Ramp *)(ep);
            Expr nb = visit_expr(op->base.get());
            Expr ns = visit_expr(op->stride.get());
            if (!nb.defined() && !ns.defined()) {
                return Expr();
            }
            return Ramp::make(nb.defined() ? std::move(nb) : Expr(op->base),
                              ns.defined() ? std::move(ns) : Expr(op->stride),
                              op->lanes);
        }
        case IRNodeType::Call:
            return visit_call((const Call *)(ep));
        case IRNodeType::Let:
            return visit_let_expr((const Let *)(ep));
        case IRNodeType::Shuffle:
            return visit_shuffle((const Shuffle *)(ep));
        case IRNodeType::VectorReduce: {
            const auto *op = (const VectorReduce *)(ep);
            Expr nv = visit_expr(op->value.get());
            if (!nv.defined()) {
                return Expr();
            }
            return VectorReduce::make(op->op, std::move(nv), op->type.lanes());
        }
        default:
            unknown_node_type_error(ep->node_type);
        }

    visit_binary:
        Expr na = visit_expr(bin_a);
        Expr nb = visit_expr(bin_b);
        if (!na.defined() && !nb.defined()) {
            return Expr();
        }
        return make_binop(ep->node_type,
                          na.defined() ? std::move(na) : Expr(bin_a),
                          nb.defined() ? std::move(nb) : Expr(bin_b));
    }

    Stmt visit_stmt(const BaseStmtNode *sp) {
        if (!sp) {
            return Stmt();
        }
        switch (sp->node_type) {
        case IRNodeType::LetStmt:
            return visit_let_stmt((const LetStmt *)(sp));
        case IRNodeType::AssertStmt: {
            const auto *op = (const AssertStmt *)(sp);
            Expr nc = visit_expr(op->condition.get());
            Expr nm = visit_expr(op->message.get());
            if (!nc.defined() && !nm.defined()) {
                return Stmt();
            }
            return op->with(nc.defined() ? nc : op->condition,
                            nm.defined() ? nm : op->message);
        }
        case IRNodeType::ProducerConsumer: {
            const auto *op = (const ProducerConsumer *)(sp);
            Stmt nb = visit_stmt(op->body.get());
            return nb.defined() ? op->with(nb) : Stmt();
        }
        case IRNodeType::For: {
            const auto *op = (const For *)(sp);
            Expr nmin = visit_expr(op->min.get());
            Expr nmax = visit_expr(op->max.get());
            Stmt nb = (op->name == find) ? Stmt() : visit_stmt(op->body.get());
            if (!nmin.defined() && !nmax.defined() && !nb.defined()) {
                return Stmt();
            }
            return op->with(nmin.defined() ? nmin : op->min,
                            nmax.defined() ? nmax : op->max,
                            nb.defined() ? nb : op->body);
        }
        case IRNodeType::Acquire: {
            const auto *op = (const Acquire *)(sp);
            Expr ns = visit_expr(op->semaphore.get());
            Expr nc = visit_expr(op->count.get());
            Stmt nb = visit_stmt(op->body.get());
            if (!ns.defined() && !nc.defined() && !nb.defined()) {
                return Stmt();
            }
            return op->with(ns.defined() ? ns : op->semaphore,
                            nc.defined() ? nc : op->count,
                            nb.defined() ? nb : op->body);
        }
        case IRNodeType::Store: {
            const auto *op = (const Store *)(sp);
            Expr np = visit_expr(op->predicate.get());
            Expr nv = visit_expr(op->value.get());
            Expr ni = visit_expr(op->index.get());
            if (!np.defined() && !nv.defined() && !ni.defined()) {
                return Stmt();
            }
            return op->with(nv.defined() ? nv : op->value,
                            ni.defined() ? ni : op->index,
                            np.defined() ? np : op->predicate,
                            op->alignment);
        }
        case IRNodeType::Provide: {
            const auto *op = (const Provide *)(sp);
            vector<Expr> new_args;
            vector<Expr> new_values;
            const bool ac = mutate_vec(op->args, new_args);
            const bool vc = mutate_vec(op->values, new_values);
            Expr np = visit_expr(op->predicate.get());
            if (!ac && !vc && !np.defined()) {
                return Stmt();
            }
            return op->with(vc ? new_values : op->values,
                            ac ? new_args : op->args,
                            np.defined() ? np : op->predicate);
        }
        case IRNodeType::Allocate: {
            const auto *op = (const Allocate *)(sp);
            vector<Expr> new_extents;
            const bool ec = mutate_vec(op->extents, new_extents);
            Stmt nb = visit_stmt(op->body.get());
            Expr nc = visit_expr(op->condition.get());
            Expr ne;
            if (op->new_expr.defined()) {
                ne = visit_expr(op->new_expr.get());
            }
            if (!ec && !nb.defined() && !nc.defined() && !ne.defined()) {
                return Stmt();
            }
            return Allocate::make(op->name, op->type, op->memory_type,
                                  ec ? new_extents : op->extents,
                                  nc.defined() ? std::move(nc) : Expr(op->condition),
                                  nb.defined() ? std::move(nb) : Stmt(op->body),
                                  ne.defined() ? std::move(ne) : Expr(op->new_expr),
                                  op->free_function, op->padding);
        }
        case IRNodeType::Free:
            return Stmt();
        case IRNodeType::Realize: {
            const auto *op = (const Realize *)(sp);
            Region new_bounds;
            const bool bc = mutate_region_lazy(op->bounds, new_bounds);
            Stmt nb = visit_stmt(op->body.get());
            Expr nc = visit_expr(op->condition.get());
            if (!bc && !nb.defined() && !nc.defined()) {
                return Stmt();
            }
            return op->with(bc ? new_bounds : op->bounds,
                            nc.defined() ? nc : op->condition,
                            nb.defined() ? nb : op->body);
        }
        case IRNodeType::Prefetch: {
            const auto *op = (const Prefetch *)(sp);
            Stmt nb = visit_stmt(op->body.get());
            Expr nc = visit_expr(op->condition.get());
            Region new_bounds;
            const bool bc = mutate_region_lazy(op->bounds, new_bounds);
            if (!bc && !nb.defined() && !nc.defined()) {
                return Stmt();
            }
            return op->with(bc ? new_bounds : op->bounds,
                            nc.defined() ? nc : op->condition,
                            nb.defined() ? nb : op->body);
        }
        case IRNodeType::Block: {
            const auto *op = (const Block *)(sp);
            Stmt nf = visit_stmt(op->first.get());
            Stmt nr = visit_stmt(op->rest.get());
            if (!nf.defined() && !nr.defined()) {
                return Stmt();
            }
            return op->with(nf.defined() ? nf : op->first,
                            nr.defined() ? nr : op->rest);
        }
        case IRNodeType::Fork: {
            const auto *op = (const Fork *)(sp);
            Stmt nf = visit_stmt(op->first.get());
            Stmt nr = visit_stmt(op->rest.get());
            if (!nf.defined() && !nr.defined()) {
                return Stmt();
            }
            return op->with(nf.defined() ? nf : op->first,
                            nr.defined() ? nr : op->rest);
        }
        case IRNodeType::IfThenElse: {
            const auto *op = (const IfThenElse *)(sp);
            Expr nc = visit_expr(op->condition.get());
            Stmt nt = visit_stmt(op->then_case.get());
            Stmt ne = visit_stmt(op->else_case.get());
            if (!nc.defined() && !nt.defined() && !ne.defined()) {
                return Stmt();
            }
            return op->with(nc.defined() ? nc : op->condition,
                            nt.defined() ? nt : op->then_case,
                            ne.defined() ? ne : op->else_case);
        }
        case IRNodeType::Evaluate: {
            const auto *op = (const Evaluate *)(sp);
            Expr nv = visit_expr(op->value.get());
            return nv.defined() ? op->with(nv) : Stmt();
        }
        case IRNodeType::Atomic: {
            const auto *op = (const Atomic *)(sp);
            Stmt nb = visit_stmt(op->body.get());
            return nb.defined() ? op->with(nb) : Stmt();
        }
        case IRNodeType::StreamingStore: {
            const auto *op = (const StreamingStore *)(sp);
            Stmt nb = visit_stmt(op->body.get());
            return nb.defined() ? StreamingStore::make(op->producer_name, std::move(nb)) : Stmt();
        }
        case IRNodeType::StreamingLoads: {
            const auto *op = (const StreamingLoads *)(sp);
            Stmt nb = visit_stmt(op->body.get());
            return nb.defined() ? StreamingLoads::make(op->names, std::move(nb)) : Stmt();
        }
        case IRNodeType::HoistedStorage: {
            const auto *op = (const HoistedStorage *)(sp);
            Stmt nb = visit_stmt(op->body.get());
            return nb.defined() ? op->with(nb) : Stmt();
        }
        default:
            unknown_node_type_error(sp->node_type);
        }
    }

    Expr operator()(const Expr &e) {
        Expr res = visit_expr(e.get());
        if (res.defined()) {
            return res;
        }
        return e;
    }

    Stmt operator()(const Stmt &s) {
        Stmt res = visit_stmt(s.get());
        if (res.defined()) {
            return res;
        }
        return s;
    }
};

class Substitute : public IRMutator {
protected:
    const map<string, Expr> &replace;
    Scope<> hidden;

    Expr find_replacement(const string &s) {
        map<string, Expr>::const_iterator iter = replace.find(s);
        if (iter != replace.end() && !hidden.contains(s)) {
            return iter->second;
        } else {
            return Expr();
        }
    }

public:
    Substitute(const map<string, Expr> &m)
        : replace(m) {
    }

    using IRMutator::visit;

    Expr visit(const Variable *v) override {
        Expr r = find_replacement(v->name);
        if (r.defined()) {
            return r;
        } else {
            return v;
        }
    }

    template<typename T>
    auto visit_let(const T *op) -> decltype(op->body) {
        decltype(op->body) orig = op;

        struct Frame {
            const T *op;
            Expr new_value;
            ScopedBinding<> bind;
        };
        std::vector<Frame> frames;
        decltype(op->body) body;
        bool values_unchanged = true;
        do {
            Expr new_value = mutate(op->value);
            values_unchanged &= new_value.same_as(op->value);
            const bool should_hide = replace.count(op->name) > 0;
            frames.push_back(Frame{op, std::move(new_value), ScopedBinding<>(should_hide, hidden, op->name)});
            body = op->body;
            if (hidden.size() == replace.size()) {
                break;
            }
            op = body.template as<T>();
        } while (op);

        auto new_body = (hidden.size() == replace.size()) ? body : mutate(body);

        if (values_unchanged &&
            new_body.same_as(body)) {
            return orig;
        } else {
            for (const auto &frame : reverse_view(frames)) {
                new_body = T::make(frame.op->name, frame.new_value, new_body);
            }
            return new_body;
        }
    }

    Expr visit(const Let *op) override {
        return visit_let(op);
    }

    Stmt visit(const LetStmt *op) override {
        return visit_let(op);
    }

    Stmt visit(const For *op) override {
        Expr new_min = mutate(op->min);
        Expr new_max = mutate(op->max);
        const bool should_hide = replace.count(op->name) > 0;
        ScopedBinding<> bind(should_hide, hidden, op->name);
        Stmt new_body = (hidden.size() == replace.size()) ? op->body : mutate(op->body);
        return op->with(new_min, new_max, new_body);
    }
};

}  // namespace

Expr substitute(const string &name, const Expr &replacement, const Expr &expr) {
    if (!replacement.defined()) {
        map<string, Expr> m;
        m[name] = replacement;
        return Substitute(m)(expr);
    }
    SubstituteOne s(name, replacement);
    return s(expr);
}

Stmt substitute(const string &name, const Expr &replacement, const Stmt &stmt) {
    if (!replacement.defined()) {
        map<string, Expr> m;
        m[name] = replacement;
        return Substitute(m)(stmt);
    }
    SubstituteOne s(name, replacement);
    return s(stmt);
}

Expr substitute(const map<string, Expr> &m, const Expr &expr) {
    if (m.empty()) {
        return expr;
    }
    if (m.size() == 1 && m.begin()->second.defined()) {
        const auto &kv = *m.begin();
        return SubstituteOne(kv.first, kv.second)(expr);
    }
    Substitute s(m);
    return s(expr);
}

Stmt substitute(const map<string, Expr> &m, const Stmt &stmt) {
    if (m.empty()) {
        return stmt;
    }
    if (m.size() == 1 && m.begin()->second.defined()) {
        const auto &kv = *m.begin();
        return SubstituteOne(kv.first, kv.second)(stmt);
    }
    Substitute s(m);
    return s(stmt);
}

namespace {

template<typename T>
auto substitute_impl(const Expr &find, const Expr &replacement, const T &ir) {
    return mutate_with(ir, [&](auto *self, const Expr &e) {
        if (equal(e, find)) {
            return replacement;
        }
        return self->mutate_base(e);
    });
}

}  // namespace

Expr substitute(const Expr &find, const Expr &replacement, const Expr &expr) {
    return substitute_impl(find, replacement, expr);
}

Stmt substitute(const Expr &find, const Expr &replacement, const Stmt &stmt) {
    return substitute_impl(find, replacement, stmt);
}

namespace {

/** Direct-switch DAG substitution for a single variable, avoiding IRGraphMutator
 * virtual dispatch and atomic refcount traffic on unchanged subtrees. */
class GraphSubstituteFast {
    const string &var;
    const Expr &value;
    PtrNodeMap cache;
    vector<Expr> owned_nodes;

    HALIDE_ALWAYS_INLINE const BaseExprNode *own(Expr e) {
        const BaseExprNode *p = e.get();
        owned_nodes.push_back(std::move(e));
        return p;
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
        if (ep->node_type <= IRNodeType::StringImm) {
            return ep;
        }
        if (ep->node_type == IRNodeType::Variable) {
            return ((const Variable *)(ep))->name == var ? value.get() : ep;
        }
        const bool cacheable = ep->ref_count.atomic_get() != 1;
        if (cacheable) {
            if (const BaseExprNode *found = cache.find(ep)) {
                return found;
            }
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
#define HALIDE_GSUB_BIN(T)                \
    case IRNodeType::T: {                 \
        const auto *op = (const T *)(ep); \
        bin_a = op->a.get();              \
        bin_b = op->b.get();              \
        goto visit_binary;                \
    }
            HALIDE_GSUB_BIN(Add)
            HALIDE_GSUB_BIN(Sub)
            HALIDE_GSUB_BIN(Mod)
            HALIDE_GSUB_BIN(Mul)
            HALIDE_GSUB_BIN(Div)
            HALIDE_GSUB_BIN(Min)
            HALIDE_GSUB_BIN(Max)
            HALIDE_GSUB_BIN(EQ)
            HALIDE_GSUB_BIN(NE)
            HALIDE_GSUB_BIN(LT)
            HALIDE_GSUB_BIN(LE)
            HALIDE_GSUB_BIN(GT)
            HALIDE_GSUB_BIN(GE)
            HALIDE_GSUB_BIN(And)
            HALIDE_GSUB_BIN(Or)
#undef HALIDE_GSUB_BIN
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
            const BaseExprNode *nb = (op->name == var) ? op->body.get() : visit_node(op->body.get());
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
                res = own(make_binop(ep->node_type, Expr(na), Expr(nb)));
            }
        }

        if (cacheable) {
            cache.insert_or_assign(ep, res);
        }
        return res;
    }

public:
    GraphSubstituteFast(const string &var, const Expr &value)
        : var(var), value(value) {
    }

    Expr operator()(const Expr &e) {
        const BaseExprNode *res = visit_node(e.get());
        return res == e.get() ? e : Expr(res);
    }
};

class GraphSubstituteStmt : public IRGraphMutator {
    GraphSubstituteFast expr_sub;

public:
    using IRGraphMutator::mutate;

    GraphSubstituteStmt(const string &var, const Expr &value)
        : expr_sub(var, value) {
    }

    Expr mutate(const Expr &e) override {
        return expr_sub(e);
    }
};

/** Fallback for undefined replacement values. */
class GraphSubstitute : public IRGraphMutator {
protected:
    string var;
    Expr value;

    using IRGraphMutator::visit;

    Expr visit(const Variable *op) override {
        if (op->name == var) {
            return value;
        } else {
            return op;
        }
    }

    Expr visit(const Let *op) override {
        Expr new_value = mutate(op->value);
        if (op->name == var) {
            return op->with(new_value, op->body);
        } else {
            return op->with(new_value, mutate(op->body));
        }
    }

public:
    GraphSubstitute(const string &var, const Expr &value)
        : var(var), value(value) {
    }
};

/** Substitute an Expr for another Expr in a graph. Unlike substitute,
 * this only checks for shallow equality. */
class GraphSubstituteExpr : public IRGraphMutator {
    Expr find, replace;

public:
    using IRGraphMutator::mutate;

    Expr mutate(const Expr &e) override {
        if (e.same_as(find)) {
            return replace;
        } else {
            return IRGraphMutator::mutate(e);
        }
    }

    GraphSubstituteExpr(const Expr &find, const Expr &replace)
        : find(find), replace(replace) {
    }
};

}  // namespace

Expr graph_substitute(const string &name, const Expr &replacement, const Expr &expr) {
    if (!replacement.defined()) {
        return GraphSubstitute(name, replacement)(expr);
    }
    return GraphSubstituteFast(name, replacement)(expr);
}

Stmt graph_substitute(const string &name, const Expr &replacement, const Stmt &stmt) {
    if (!replacement.defined()) {
        return GraphSubstitute(name, replacement)(stmt);
    }
    return GraphSubstituteStmt(name, replacement)(stmt);
}

Expr graph_substitute(const Expr &find, const Expr &replacement, const Expr &expr) {
    return GraphSubstituteExpr(find, replacement)(expr);
}

Stmt graph_substitute(const Expr &find, const Expr &replacement, const Stmt &stmt) {
    return GraphSubstituteExpr(find, replacement)(stmt);
}

namespace {

/** Single-pass top-down DAG let-inliner replacing the O(K * N) nested
 * graph_substitute() calls in SubstituteInAllLets. */
class SubstituteInAllLetsFast {
    Scope<const BaseExprNode *> scope;
    PtrNodeMap cache;
    vector<Expr> owned_nodes;

    HALIDE_ALWAYS_INLINE const BaseExprNode *own(Expr e) {
        const BaseExprNode *p = e.get();
        owned_nodes.push_back(std::move(e));
        return p;
    }

    HALIDE_NEVER_INLINE const BaseExprNode *visit_let(const Let *op) {
        PtrNodeMap saved_cache;
        saved_cache.swap(cache);

        vector<Scope<const BaseExprNode *>::PushToken> tokens;
        const BaseExprNode *body_p = nullptr;
        while (op) {
            const BaseExprNode *val_p = visit_node(op->value.get());
            if (!cache.empty()) {
                cache.clear();
            }
            tokens.push_back(scope.push(op->name, val_p));
            body_p = op->body.get();
            op = (body_p && body_p->node_type == IRNodeType::Let) ? (const Let *)(body_p) : nullptr;
        }
        const BaseExprNode *res = visit_node(body_p);
        for (auto it = tokens.rbegin(); it != tokens.rend(); ++it) {
            scope.pop(*it);
        }
        saved_cache.swap(cache);
        return res;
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
        if (ep->node_type <= IRNodeType::StringImm) {
            return ep;
        }
        if (ep->node_type == IRNodeType::Variable) {
            if (scope.size() != 0) {
                if (const BaseExprNode *const *bound = scope.find(((const Variable *)(ep))->name)) {
                    return *bound;
                }
            }
            return ep;
        }
        const bool cacheable = ep->ref_count.atomic_get() != 1;
        if (cacheable) {
            if (const BaseExprNode *found = cache.find(ep)) {
                return found;
            }
        }

        const BaseExprNode *res = ep;
        const BaseExprNode *bin_a = nullptr;
        const BaseExprNode *bin_b = nullptr;

        switch (ep->node_type) {
        case IRNodeType::Let:
            res = visit_let((const Let *)(ep));
            break;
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
#define HALIDE_SIAL_BIN(T)                \
    case IRNodeType::T: {                 \
        const auto *op = (const T *)(ep); \
        bin_a = op->a.get();              \
        bin_b = op->b.get();              \
        goto visit_binary;                \
    }
            HALIDE_SIAL_BIN(Add)
            HALIDE_SIAL_BIN(Sub)
            HALIDE_SIAL_BIN(Mod)
            HALIDE_SIAL_BIN(Mul)
            HALIDE_SIAL_BIN(Div)
            HALIDE_SIAL_BIN(Min)
            HALIDE_SIAL_BIN(Max)
            HALIDE_SIAL_BIN(EQ)
            HALIDE_SIAL_BIN(NE)
            HALIDE_SIAL_BIN(LT)
            HALIDE_SIAL_BIN(LE)
            HALIDE_SIAL_BIN(GT)
            HALIDE_SIAL_BIN(GE)
            HALIDE_SIAL_BIN(And)
            HALIDE_SIAL_BIN(Or)
#undef HALIDE_SIAL_BIN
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
                res = own(make_binop(ep->node_type, Expr(na), Expr(nb)));
            }
        }

        if (cacheable) {
            cache.insert_or_assign(ep, res);
        }
        return res;
    }

public:
    Expr operator()(const Expr &e) {
        const BaseExprNode *res = visit_node(e.get());
        return res == e.get() ? e : Expr(res);
    }
};

class SubstituteInAllLetsStmt : public IRGraphMutator {
    SubstituteInAllLetsFast expr_inliner;

public:
    using IRGraphMutator::mutate;

    Expr mutate(const Expr &e) override {
        return expr_inliner(e);
    }
};

}  // namespace

Expr substitute_in_all_lets(const Expr &expr) {
    return SubstituteInAllLetsFast()(expr);
}

Stmt substitute_in_all_lets(const Stmt &stmt) {
    return SubstituteInAllLetsStmt()(stmt);
}

}  // namespace Internal
}  // namespace Halide
