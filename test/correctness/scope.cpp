#include "Halide.h"

#include <iostream>
#include <map>
#include <random>
#include <string>
#include <vector>

using namespace Halide::Internal;

namespace {

void check(bool cond, const char *msg) {
    if (!cond) {
        std::cerr << "Scope test failed: " << msg << "\n";
        exit(1);
    }
}

void test_empty_and_basic() {
    Scope<int> s;
    check(s.size() == 0, "empty size");
    check(!s.contains("x"), "empty contains");
    check(s.find("x") == nullptr, "empty find");
    check(s.shallow_find("x") == nullptr, "empty shallow_find");
    check(s.count("x") == 0, "empty count");
    check(s.names().empty(), "empty names");

    const Scope<int> &empty = Scope<int>::empty_scope();
    check(empty.size() == 0, "empty_scope size");
    check(empty.find("x") == nullptr, "empty_scope find");

    s.push("a", 10);
    s.push("b", 20);
    check(s.size() == 2, "size after 2 pushes");
    check(s.contains("a") && s.contains("b"), "contains a and b");
    check(s.get("a") == 10 && s.get("b") == 20, "get a and b");
    check(s.count("a") == 1, "count a == 1");

    // Shadowing
    s.push("a", 30);
    check(s.size() == 2, "size unchanged on shadow");
    check(s.count("a") == 2, "count a == 2");
    check(s.get("a") == 30, "get shadowed a");
    s.ref("a") = 31;
    check(s.get("a") == 31, "ref mutates top");

    // Pop shadowed restores outer value
    s.pop("a");
    check(s.size() == 2, "size after pop shadow");
    check(s.count("a") == 1, "count a == 1 after pop");
    check(s.get("a") == 10, "restored a == 10");

    // Pop remaining removes key
    s.pop("a");
    check(s.size() == 1, "size after removing a");
    check(!s.contains("a"), "a removed");
    check(s.find("a") == nullptr, "find(a) == nullptr");
    check(s.count("a") == 0, "count(a) == 0");

    s.pop("b");
    check(s.size() == 0, "empty again");
    check(s.names().empty(), "empty names again");
}

void test_pointer_stability_and_chunk_growth() {
    // Exercises inline entries (<=4), first overflow chunk (5..20),
    // and multiple overflow chunks + table rehashes (>64).
    Scope<int> s;
    constexpr int N = 120;
    std::vector<std::string> keys;
    std::vector<const int *> ptrs;
    keys.reserve(N);
    ptrs.reserve(N);

    for (int i = 0; i < N; i++) {
        keys.push_back("var_" + std::to_string(i));
        auto tok = s.push(keys.back(), i * 7);
        const int *p = s.find(keys.back());
        check(p != nullptr && *p == i * 7, "initial find");
        check(&s.ref(tok) == p, "ref(PushToken) matches find()");
        ptrs.push_back(p);
    }
    check(s.size() == static_cast<size_t>(N), "size == N");

    // All pointers captured before rehashes and chunk allocations must remain valid.
    for (int i = 0; i < N; i++) {
        check(*ptrs[i] == i * 7, "pointer stable across rehash/chunk growth");
        check(s.find(keys[i]) == ptrs[i], "find returns identical pointer");
    }

    // Pop even entries in non-LIFO order to exercise backward-shift erase & free list.
    for (int i = 0; i < N; i += 2) {
        s.pop(keys[i]);
    }
    check(s.size() == static_cast<size_t>(N / 2), "size after popping evens");
    for (int i = 0; i < N; i++) {
        if (i % 2 == 0) {
            check(s.find(keys[i]) == nullptr, "even key gone");
        } else {
            check(s.find(keys[i]) == ptrs[i], "odd pointer still stable after erases");
            check(*ptrs[i] == i * 7, "odd value intact");
        }
    }

    // Re-insert new keys to reuse freed slots while odd pointers stay stable.
    for (int i = 0; i < N; i += 2) {
        s.push("reused_" + std::to_string(i), i * 11 + 1);
    }
    for (int i = 1; i < N; i += 2) {
        check(s.find(keys[i]) == ptrs[i] && *ptrs[i] == i * 7, "odd pointers stable after slot reuse");
    }
}

void test_tokens_hashed_and_containing_scope() {
    Scope<int> outer;
    Scope<int> mid;
    Scope<int> inner;
    mid.set_containing_scope(&outer);
    inner.set_containing_scope(&mid);

    outer.push("x", 1);
    outer.push("only_outer", 2);
    mid.push("y", 3);
    mid.push("x", 4);

    // Pre-hashed APIs
    const std::string sx = "x";
    const std::string sy = "y";
    const std::string so = "only_outer";
    const std::string sz = "z";
    const uint64_t hx = Scope<int>::hash_key(sx);
    const uint64_t hy = Scope<int>::hash_key(sy);
    const uint64_t ho = Scope<int>::hash_key(so);
    const uint64_t hz = Scope<int>::hash_key(sz);

    check(*inner.find_hashed(sx, hx) == 4, "inner finds mid x");
    check(inner.shallow_find_hashed(sx, hx) == nullptr, "inner shallow_find misses mid x");
    check(*inner.find_hashed(so, ho) == 2, "inner finds outer");
    check(*inner.find_hashed(sy, hy) == 3, "inner finds mid y");
    check(inner.find_hashed(sz, hz) == nullptr, "inner misses z");

    auto tok_x = inner.push_hashed(sx, hx, 100);
    auto tok_z = inner.push_hashed(sz, hz, 200);
    check(*inner.shallow_find_hashed(sx, hx) == 100, "inner shallow_find sees pushed x");
    check(inner.ref(tok_x) == 100, "ref(tok_x)");
    inner.ref(tok_z) = 201;
    check(*inner.find_hashed(sz, hz) == 201, "ref(tok_z) mutation");

    // Non-LIFO token pop
    inner.pop(tok_x);
    check(*inner.find_hashed(sx, hx) == 4, "after pop tok_x sees mid x");
    check(*inner.find_hashed(sz, hz) == 201, "tok_z unaffected");
    inner.pop(tok_z);
    check(inner.find_hashed(sz, hz) == nullptr, "z removed");

    // ScopedBinding<int> move & conditional binding
    {
        ScopedBinding<int> b_false(false, inner, "cond", 1);
        check(!b_false.bound() && !inner.contains("cond"), "false conditional ScopedBinding");
        ScopedBinding<int> b_true(true, inner, "cond", 42);
        check(b_true.bound() && inner.get("cond") == 42, "true conditional ScopedBinding");
        ScopedBinding<int> b_moved(std::move(b_true));
        check(!b_true.bound() && b_moved.bound() && inner.get("cond") == 42, "moved ScopedBinding");
    }
    check(!inner.contains("cond"), "ScopedBinding popped on scope exit");

    // Deterministic sorted names()
    Scope<int> ns;
    ns.push("zebra", 1);
    ns.push("apple", 2);
    ns.push("mango", 3);
    check(ns.names() == "  apple\n  mango\n  zebra\n", "names() is sorted");
}

void test_void_scope_and_move_swap() {
    Scope<> outer;
    Scope<> inner;
    inner.set_containing_scope(&outer);

    auto t1 = outer.push("a");
    auto t2 = inner.push("b");
    auto t3 = inner.push("b");
    check(inner.contains("a") && inner.contains("b"), "void scope contains");
    check(inner.count("b") == 2, "void scope count");
    check(inner.size() == 1, "void scope size");

    {
        ScopedBinding<> bind_f(false, inner, "c");
        check(!inner.contains("c"), "void ScopedBinding false");
        ScopedBinding<> bind_t(true, inner, "c");
        check(inner.contains("c"), "void ScopedBinding true");
        ScopedBinding<> bind_m(std::move(bind_t));
        check(inner.contains("c"), "void ScopedBinding moved");
    }
    check(!inner.contains("c"), "void ScopedBinding popped");

    inner.pop(t3);
    check(inner.count("b") == 1, "void scope pop token 1");
    inner.pop(t2);
    check(!inner.contains("b") && inner.size() == 0, "void scope pop token 2");
    outer.pop(t1);
    check(!inner.contains("a"), "void outer pop");

    // Move & swap between empty and populated scopes (preserving pointer stability)
    Scope<int> a;
    a.push("k1", 11);
    a.push("k2", 22);
    const int *p1 = a.find("k1");
    Scope<int> b(std::move(a));
    check(a.size() == 0 && b.size() == 2, "move ctor sizes");
    check(b.find("k1") == p1 && *p1 == 11, "pointer stable across move");

    Scope<int> c;
    c.swap(b);
    check(b.size() == 0 && c.size() == 2, "swap sizes");
    check(c.find("k1") == p1 && *p1 == 11, "pointer stable across swap");

    Scope<int> d;
    d.push("old", 99);
    d = std::move(c);
    check(c.size() == 0 && d.size() == 2 && d.find("k1") == p1 && !d.contains("old"), "move assign");
}

void test_randomized_differential() {
    std::mt19937 rng(12345);
    Scope<int> s;
    std::map<std::string, std::vector<int>> ref;
    std::vector<std::pair<std::string, Scope<int>::PushToken>> active_tokens;

    constexpr int kNumNames = 48;
    std::vector<std::string> names;
    names.reserve(kNumNames);
    for (int i = 0; i < kNumNames; i++) {
        names.push_back("v" + std::to_string(i));
    }

    for (int step = 0; step < 10000; step++) {
        int op = rng() % 100;
        if (op < 55 || active_tokens.empty()) {
            const std::string &name = names[rng() % kNumNames];
            int val = static_cast<int>(rng() % 100000);
            auto tok = (op % 2 == 0) ? s.push(name, val) :
                                       s.push_hashed(name, Scope<int>::hash_key(name), val);
            ref[name].push_back(val);
            active_tokens.push_back({name, tok});
        } else if (op < 80) {
            // Pop by name
            size_t idx = rng() % active_tokens.size();
            std::string name = active_tokens[idx].first;
            // Remove the most recent token for `name` (stack semantics per key).
            for (size_t j = active_tokens.size(); j-- > 0;) {
                if (active_tokens[j].first == name) {
                    active_tokens.erase(active_tokens.begin() + static_cast<ptrdiff_t>(j));
                    break;
                }
            }
            s.pop(name);
            ref[name].pop_back();
            if (ref[name].empty()) {
                ref.erase(name);
            }
        } else {
            // Pop by token (always pop top-most token of its key; arbitrary key order).
            size_t idx = rng() % active_tokens.size();
            std::string name = active_tokens[idx].first;
            Scope<int>::PushToken tok;
            for (size_t j = active_tokens.size(); j-- > 0;) {
                if (active_tokens[j].first == name) {
                    tok = active_tokens[j].second;
                    active_tokens.erase(active_tokens.begin() + static_cast<ptrdiff_t>(j));
                    break;
                }
            }
            s.pop(tok);
            ref[name].pop_back();
            if (ref[name].empty()) {
                ref.erase(name);
            }
        }

        check(s.size() == ref.size(), "differential size mismatch");
        if (step % 50 == 0) {
            for (const std::string &name : names) {
                auto it = ref.find(name);
                const int *got = s.find(name);
                const int *got_h = s.find_hashed(name, Scope<int>::hash_key(name));
                check(got == got_h, "find vs find_hashed mismatch");
                if (it == ref.end()) {
                    check(got == nullptr, "expected absent");
                    check(s.count(name) == 0, "expected count 0");
                } else {
                    check(got != nullptr && *got == it->second.back(), "expected top value");
                    check(s.count(name) == it->second.size(), "expected count");
                }
            }
        }
    }

    // Drain everything via tokens.
    while (!active_tokens.empty()) {
        s.pop(active_tokens.back().second);
        active_tokens.pop_back();
    }
    check(s.size() == 0, "drained empty");
}

}  // namespace

int main() {
    test_empty_and_basic();
    test_pointer_stability_and_chunk_growth();
    test_tokens_hashed_and_containing_scope();
    test_void_scope_and_move_swap();
    test_randomized_differential();
    printf("Success!\n");
    return 0;
}
