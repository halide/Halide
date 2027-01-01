#ifndef HALIDE_SCOPE_H
#define HALIDE_SCOPE_H

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <map>
#include <memory>
#include <new>
#include <stack>
#include <string>
#include <utility>
#include <vector>

#include "Debug.h"
#include "Error.h"

/** \file
 * Defines the Scope class, which is used for keeping track of names in a scope while traversing IR
 */

namespace Halide {
namespace Internal {

/** A stack which can store one item very efficiently. Using this
 * instead of std::stack speeds up Scope substantially. */
template<typename T>
class SmallStack {
private:
    T _top;
    std::vector<T> _rest;
    bool _empty = true;

public:
    SmallStack() = default;

    void pop() {
        if (_rest.empty()) {
            _empty = true;
            _top = T();
        } else {
            _top = std::move(_rest.back());
            _rest.pop_back();
        }
    }

    void push(T t) {
        if (!_empty) {
            _rest.push_back(std::move(_top));
        }
        _top = std::move(t);
        _empty = false;
    }

    T top() const {
        return _top;
    }

    T &top_ref() {
        return _top;
    }

    const T &top_ref() const {
        return _top;
    }

    bool empty() const {
        return _empty;
    }

    size_t size() const {
        return _empty ? 0 : (_rest.size() + 1);
    }
};

template<>
class SmallStack<void> {
    // A stack of voids. Voids are all the same, so just record how many voids are in the stack
    int counter = 0;

public:
    void pop() {
        counter--;
    }
    void push() {
        counter++;
    }
    bool empty() const {
        return counter == 0;
    }
    size_t size() const {
        return static_cast<size_t>(counter);
    }
};

/** A common pattern when traversing Halide IR is that you need to
 * keep track of stuff when you find a Let or a LetStmt, and that it
 * should hide previous values with the same name until you leave the
 * Let or LetStmt nodes This class helps with that. */
template<typename T = void>
class Scope {
private:
    static constexpr uint32_t kEmpty = ~0u;
    // Pack a 12-bit hash fingerprint into the upper bits of each 32-bit bucket
    // ((h >> 52) << 20 | slot) so 99.98% of probe collisions are rejected
    // inside the bucket cache line without chasing cold Entry pointers.
    // Slot indices are strictly < kSlotMask (max 1,048,574 entries per Scope),
    // guaranteeing no packed bucket can ever equal kEmpty (~0u).
    static constexpr uint32_t kSlotBits = 20;
    static constexpr uint32_t kSlotMask = (1u << kSlotBits) - 1;
    static constexpr uint32_t kTagMask = ~kSlotMask;
    // Keep Impl well under glibc's 1032-byte tcache limit so short-lived small
    // Scopes (1..4 entries) allocate/free via fast O(1) tcache bins, while
    // larger Scopes grow in 16-entry chunks.
    static constexpr uint32_t kInlineEntries = 4;
    static constexpr uint32_t kExtraChunkBits = 4;
    static constexpr uint32_t kExtraChunkSize = 1u << kExtraChunkBits;
    static constexpr uint32_t kExtraChunkMask = kExtraChunkSize - 1;
    static constexpr uint32_t kInlineBuckets = 8;

    static HALIDE_ALWAYS_INLINE uint32_t hash_tag(uint64_t h) noexcept {
        return static_cast<uint32_t>(h >> 52) << kSlotBits;
    }

    static HALIDE_ALWAYS_INLINE uint32_t pack_bucket(uint64_t h, uint32_t slot) noexcept {
        return hash_tag(h) | slot;
    }

    struct Entry {
        std::string name;
        uint64_t hash = 0;
        SmallStack<T> stack;
        uint32_t next_free = kEmpty;
    };

    // Allocated lazily on first push() so empty Scopes are just 16 bytes with
    // zero heap allocations and a single-branch destructor/lookup. Because Impl
    // never moves once allocated, both the inline first chunk (4 entries) and
    // extra chunks (16 entries each) give 100% pointer stability across
    // push/pop/rehash/move/swap. Small non-empty Scopes (<= 4 distinct active
    // names) need only 1 tcache-sized heap allocation total, with placement-new
    // only on pushed slots.
    struct Impl {
        uint32_t *buckets_ptr = nullptr;
        uint32_t bucket_mask = kInlineBuckets - 1;
        uint32_t num_entries = 0;
        uint32_t active_count = 0;
        uint32_t free_head = kEmpty;
        uint32_t inline_buckets[kInlineBuckets];
        std::vector<uint32_t> heap_buckets;
        std::vector<Entry *> extra_chunks;
        alignas(Entry) unsigned char chunk0_storage[sizeof(Entry) * kInlineEntries];

        Impl() {
            for (uint32_t &b : inline_buckets) {
                b = kEmpty;
            }
            buckets_ptr = inline_buckets;
        }

        Impl(const Impl &) = delete;
        Impl &operator=(const Impl &) = delete;

        static Entry *alloc_chunk() {
            return static_cast<Entry *>(
                ::operator new(sizeof(Entry) * kExtraChunkSize, std::align_val_t{alignof(Entry)}));
        }

        static void free_chunk(Entry *p) noexcept {
            ::operator delete(p, std::align_val_t{alignof(Entry)});
        }

        ~Impl() {
            for (uint32_t i = 0; i < num_entries; i++) {
                entry_at(i).~Entry();
            }
            for (Entry *c : extra_chunks) {
                free_chunk(c);
            }
        }

        HALIDE_ALWAYS_INLINE Entry &entry_at(uint32_t slot) {
            if (slot < kInlineEntries) {
                return *std::launder(reinterpret_cast<Entry *>(chunk0_storage) + slot);
            }
            const uint32_t extra = slot - kInlineEntries;
            return extra_chunks[extra >> kExtraChunkBits][extra & kExtraChunkMask];
        }

        HALIDE_ALWAYS_INLINE const Entry &entry_at(uint32_t slot) const {
            if (slot < kInlineEntries) {
                return *std::launder(reinterpret_cast<const Entry *>(chunk0_storage) + slot);
            }
            const uint32_t extra = slot - kInlineEntries;
            return extra_chunks[extra >> kExtraChunkBits][extra & kExtraChunkMask];
        }

        uint32_t alloc_entry() {
            if (free_head != kEmpty) {
                const uint32_t slot = free_head;
                Entry &e = entry_at(slot);
                free_head = e.next_free;
                e.next_free = kEmpty;
                return slot;
            }
            const uint32_t slot = num_entries;
            internal_assert(slot < kSlotMask) << "Scope exceeded max capacity";
            void *mem = nullptr;
            if (slot < kInlineEntries) {
                mem = static_cast<void *>(reinterpret_cast<Entry *>(chunk0_storage) + slot);
            } else {
                const uint32_t extra = slot - kInlineEntries;
                if ((extra & kExtraChunkMask) == 0) {
                    extra_chunks.push_back(alloc_chunk());
                }
                mem = static_cast<void *>(extra_chunks[extra >> kExtraChunkBits] + (extra & kExtraChunkMask));
            }
            ::new (mem) Entry();
            num_entries = slot + 1;
            return slot;
        }

        void rehash(uint32_t new_cap) {
            const uint32_t new_mask = new_cap - 1;
            std::vector<uint32_t> new_buckets(new_cap, kEmpty);
            const uint32_t old_cap = bucket_mask + 1;
            for (uint32_t i = 0; i < old_cap; i++) {
                const uint32_t b = buckets_ptr[i];
                if (b != kEmpty) {
                    const uint32_t slot = b & kSlotMask;
                    uint32_t idx = static_cast<uint32_t>(entry_at(slot).hash) & new_mask;
                    while (new_buckets[idx] != kEmpty) {
                        idx = (idx + 1) & new_mask;
                    }
                    new_buckets[idx] = b;
                }
            }
            heap_buckets = std::move(new_buckets);
            buckets_ptr = heap_buckets.data();
            bucket_mask = new_mask;
        }

        HALIDE_ALWAYS_INLINE uint32_t find_slot_hashed(const std::string &name, uint64_t h) const {
            if (active_count == 0) {
                return kEmpty;
            }
            const uint32_t mask = bucket_mask;
            const uint32_t want_tag = hash_tag(h);
            uint32_t idx = static_cast<uint32_t>(h) & mask;
            while (true) {
                const uint32_t b = buckets_ptr[idx];
                if (b == kEmpty) {
                    return kEmpty;
                }
                if ((b & kTagMask) == want_tag) {
                    const uint32_t slot = b & kSlotMask;
                    const Entry &e = entry_at(slot);
                    if (e.hash == h && e.name == name) {
                        return slot;
                    }
                }
                idx = (idx + 1) & mask;
            }
        }

        uint32_t find_or_insert_slot_hashed(const std::string &name, uint64_t h) {
            if ((active_count + 1) * 10 > (bucket_mask + 1) * 7) {
                rehash((bucket_mask + 1) * 2);
            }
            const uint32_t mask = bucket_mask;
            const uint32_t want_tag = hash_tag(h);
            uint32_t idx = static_cast<uint32_t>(h) & mask;
            while (true) {
                const uint32_t b = buckets_ptr[idx];
                if (b == kEmpty) {
                    const uint32_t new_slot = alloc_entry();
                    Entry &e = entry_at(new_slot);
                    e.name = name;
                    e.hash = h;
                    buckets_ptr[idx] = want_tag | new_slot;
                    active_count++;
                    return new_slot;
                }
                if ((b & kTagMask) == want_tag) {
                    const uint32_t slot = b & kSlotMask;
                    const Entry &e = entry_at(slot);
                    if (e.hash == h && e.name == name) {
                        return slot;
                    }
                }
                idx = (idx + 1) & mask;
            }
        }

        uint32_t find_or_insert_slot(const std::string &name) {
            return find_or_insert_slot_hashed(name, hash_key(name));
        }

        void erase_bucket_at(uint32_t hole) {
            const uint32_t mask = bucket_mask;
            uint32_t cur = (hole + 1) & mask;
            while (buckets_ptr[cur] != kEmpty) {
                const uint32_t b = buckets_ptr[cur];
                const uint32_t slot = b & kSlotMask;
                const uint32_t home = static_cast<uint32_t>(entry_at(slot).hash) & mask;
                if (((hole - home) & mask) < ((cur - home) & mask)) {
                    buckets_ptr[hole] = b;
                    hole = cur;
                }
                cur = (cur + 1) & mask;
            }
            buckets_ptr[hole] = kEmpty;
        }
    };

    std::unique_ptr<Impl> impl;
    const Scope<T> *containing_scope = nullptr;

    HALIDE_ALWAYS_INLINE uint32_t find_slot(const std::string &name) const {
        if (!impl || impl->active_count == 0) {
            return kEmpty;
        }
        return impl->find_slot_hashed(name, hash_key(name));
    }

    HALIDE_ALWAYS_INLINE const Entry *find_entry_in_chain_hashed(const std::string &name, uint64_t h) const {
        const Scope<T> *s = this;
        do {
            if (s->impl) {
                const uint32_t slot = s->impl->find_slot_hashed(name, h);
                if (slot != kEmpty) {
                    const Entry &e = s->impl->entry_at(slot);
                    if (!e.stack.empty()) {
                        return &e;
                    }
                }
            }
            s = s->containing_scope;
        } while (s);
        return nullptr;
    }

    HALIDE_ALWAYS_INLINE const Entry *find_entry_in_chain(const std::string &name) const {
        const Scope<T> *s = this;
        while (s && (!s->impl || s->impl->active_count == 0)) {
            s = s->containing_scope;
        }
        if (!s) {
            return nullptr;
        }
        return s->find_entry_in_chain_hashed(name, hash_key(name));
    }

public:
    static HALIDE_ALWAYS_INLINE uint64_t hash_key(const std::string &s) {
        const size_t n = s.size();
        const unsigned char *p = reinterpret_cast<const unsigned char *>(s.data());
        uint64_t h = 14695981039346656037ULL ^ n;
        size_t i = 0;
        while (i + 8 <= n) {
            uint64_t w;
            std::memcpy(&w, p + i, 8);
            h ^= w;
            h *= 1099511628211ULL;
            i += 8;
        }
        for (; i < n; i++) {
            h ^= p[i];
            h *= 1099511628211ULL;
        }
        h ^= h >> 33;
        return h;
    }
    Scope() = default;
    ~Scope() = default;

    Scope(Scope &&that) noexcept
        : impl(std::move(that.impl)),
          containing_scope(that.containing_scope) {
        that.containing_scope = nullptr;
    }

    Scope &operator=(Scope &&that) noexcept {
        if (this != &that) {
            impl = std::move(that.impl);
            containing_scope = that.containing_scope;
            that.containing_scope = nullptr;
        }
        return *this;
    }

    // Copying a scope object copies a large table full of strings and
    // stacks. Bad idea.
    Scope(const Scope<T> &) = delete;
    Scope<T> &operator=(const Scope<T> &) = delete;

    /** Set the parent scope. If lookups fail in this scope, they
     * check the containing scope before returning an error. Caller is
     * responsible for managing the memory of the containing scope. */
    void set_containing_scope(const Scope<T> *s) {
        containing_scope = s;
    }

    /** A const ref to an empty scope. Useful for default function
     * arguments, which would otherwise require a copy constructor
     * (with llvm in c++98 mode) */
    static const Scope<T> &empty_scope() {
        static Scope<T> _empty_scope;
        return _empty_scope;
    }

    /** Retrieve the value referred to by a name */
    template<typename T2 = T,
             typename = std::enable_if_t<!std::is_void_v<T2>>>
    T2 get(const std::string &name) const {
        if (const Entry *e = find_entry_in_chain(name)) {
            return e->stack.top();
        }
        internal_error << "Name not in Scope: " << name << "\n"
                       << names();
        return T2();
    }

    /** Return a reference to an entry. Does not consider the containing scope. */
    template<typename T2 = T,
             typename = std::enable_if_t<!std::is_void_v<T2>>>
    T2 &ref(const std::string &name) {
        const uint32_t slot = find_slot(name);
        if (slot == kEmpty || impl->entry_at(slot).stack.empty()) {
            internal_error << "Name not in Scope: " << name << "\n"
                           << names();
        }
        return impl->entry_at(slot).stack.top_ref();
    }

    /** Returns a const pointer to an entry if it exists in this scope or any
     * containing scope, or nullptr if it does not. Use this instead of if
     * (scope.contains(foo)) { ... scope.get(foo) ... } to avoid doing two
     * lookups. */
    template<typename T2 = T,
             typename = std::enable_if_t<!std::is_void_v<T2>>>
    const T2 *find(const std::string &name) const {
        if (const Entry *e = find_entry_in_chain(name)) {
            return &(e->stack.top_ref());
        }
        return nullptr;
    }

    /** Pre-hashed variant of find() using h = Scope::hash_key(name). */
    template<typename T2 = T,
             typename = std::enable_if_t<!std::is_void_v<T2>>>
    HALIDE_ALWAYS_INLINE const T2 *find_hashed(const std::string &name, uint64_t h) const {
        if (const Entry *e = find_entry_in_chain_hashed(name, h)) {
            return &(e->stack.top_ref());
        }
        return nullptr;
    }

    /** A version of find that returns a non-const pointer, but ignores
     * containing scope. */
    template<typename T2 = T,
             typename = std::enable_if_t<!std::is_void_v<T2>>>
    T2 *shallow_find(const std::string &name) {
        const uint32_t slot = find_slot(name);
        if (slot == kEmpty) {
            return nullptr;
        }
        Entry &e = impl->entry_at(slot);
        return e.stack.empty() ? nullptr : &(e.stack.top_ref());
    }

    /** Pre-hashed variant of shallow_find() using h = Scope::hash_key(name). */
    template<typename T2 = T,
             typename = std::enable_if_t<!std::is_void_v<T2>>>
    HALIDE_ALWAYS_INLINE T2 *shallow_find_hashed(const std::string &name, uint64_t h) {
        if (!impl || impl->active_count == 0) {
            return nullptr;
        }
        const uint32_t slot = impl->find_slot_hashed(name, h);
        if (slot == kEmpty) {
            return nullptr;
        }
        Entry &e = impl->entry_at(slot);
        return e.stack.empty() ? nullptr : &(e.stack.top_ref());
    }

    /** Tests if a name is in scope. If you plan to use the value if it is, call
     * find instead. */
    bool contains(const std::string &name) const {
        return find_entry_in_chain(name) != nullptr;
    }

    /** How many nested definitions of a single name exist? */
    size_t count(const std::string &name) const {
        const uint32_t slot = find_slot(name);
        if (slot == kEmpty) {
            return 0;
        }
        return impl->entry_at(slot).stack.size();
    }

    /** How many distinct names exist (does not count nested definitions of the same name) */
    size_t size() const {
        return impl ? impl->active_count : 0;
    }

    struct PushToken {
        uint32_t slot = kEmpty;
    };

    /** Return a reference to an entry using a token returned by push(). */
    template<typename T2 = T,
             typename = std::enable_if_t<!std::is_void_v<T2>>>
    T2 &ref(PushToken p) {
        internal_assert(impl && p.slot < impl->num_entries);
        return impl->entry_at(p.slot).stack.top_ref();
    }

    /** Add a new (name, value) pair to the current scope. Hide old values that
     * have this name until we pop this name. Returns a token that can be used
     * to pop the same value without doing a fresh lookup.
     */
    template<typename T2 = T,
             typename = std::enable_if_t<!std::is_void_v<T2>>>
    PushToken push(const std::string &name, T2 &&value) {
        if (!impl) {
            impl = std::make_unique<Impl>();
        }
        const uint32_t slot = impl->find_or_insert_slot(name);
        impl->entry_at(slot).stack.push(std::forward<T2>(value));
        return PushToken{slot};
    }

    template<typename T2 = T,
             typename = std::enable_if_t<!std::is_void_v<T2>>>
    PushToken push_hashed(const std::string &name, uint64_t h, T2 &&value) {
        if (!impl) {
            impl = std::make_unique<Impl>();
        }
        const uint32_t slot = impl->find_or_insert_slot_hashed(name, h);
        impl->entry_at(slot).stack.push(std::forward<T2>(value));
        return PushToken{slot};
    }

    template<typename T2 = T,
             typename = std::enable_if_t<std::is_void_v<T2>>>
    PushToken push(const std::string &name) {
        if (!impl) {
            impl = std::make_unique<Impl>();
        }
        const uint32_t slot = impl->find_or_insert_slot(name);
        impl->entry_at(slot).stack.push();
        return PushToken{slot};
    }

    /** A name goes out of scope. Restore whatever its old value
     * was (or remove it entirely if there was nothing else of the
     * same name in an outer scope) */
    void pop(const std::string &name) {
        if (!impl || impl->active_count == 0) {
            internal_error << "Name not in Scope: " << name << "\n"
                           << names();
        }
        Impl &im = *impl;
        const uint32_t mask = im.bucket_mask;
        const uint64_t h = hash_key(name);
        const uint32_t want_tag = hash_tag(h);
        uint32_t idx = static_cast<uint32_t>(h) & mask;
        while (true) {
            const uint32_t b = im.buckets_ptr[idx];
            if (b == kEmpty) {
                internal_error << "Name not in Scope: " << name << "\n"
                               << names();
            }
            if ((b & kTagMask) == want_tag) {
                const uint32_t slot = b & kSlotMask;
                Entry &e = im.entry_at(slot);
                if (e.hash == h && e.name == name) {
                    e.stack.pop();
                    if (e.stack.empty()) {
                        im.erase_bucket_at(idx);
                        e.name.clear();
                        e.next_free = im.free_head;
                        im.free_head = slot;
                        im.active_count--;
                    }
                    return;
                }
            }
            idx = (idx + 1) & mask;
        }
    }

    /** Pop a name using a token returned by push instead of a string. */
    void pop(PushToken p) {
        internal_assert(impl && p.slot < impl->num_entries);
        Impl &im = *impl;
        Entry &e = im.entry_at(p.slot);
        e.stack.pop();
        if (e.stack.empty()) {
            const uint32_t mask = im.bucket_mask;
            const uint32_t target = pack_bucket(e.hash, p.slot);
            uint32_t idx = static_cast<uint32_t>(e.hash) & mask;
            while (im.buckets_ptr[idx] != target) {
                idx = (idx + 1) & mask;
            }
            im.erase_bucket_at(idx);
            e.name.clear();
            e.next_free = im.free_head;
            im.free_head = p.slot;
            im.active_count--;
        }
    }

    /** The names in this scope, one per line, for debugging. Does not include
     * any containing scope. */
    std::string names() const {
        if (!impl || impl->active_count == 0) {
            return {};
        }
        std::vector<std::string> sorted;
        sorted.reserve(impl->active_count);
        const uint32_t cap = impl->bucket_mask + 1;
        for (uint32_t i = 0; i < cap; i++) {
            const uint32_t b = impl->buckets_ptr[i];
            if (b != kEmpty) {
                sorted.push_back(impl->entry_at(b & kSlotMask).name);
            }
        }
        std::sort(sorted.begin(), sorted.end());
        std::string result;
        for (const auto &n : sorted) {
            result += "  " + n + "\n";
        }
        return result;
    }

    void swap(Scope<T> &other) noexcept {
        impl.swap(other.impl);
        std::swap(containing_scope, other.containing_scope);
    }
};

/** Helper class for pushing/popping Scope<> values, to allow
 * for early-exit in Visitor/Mutators that preserves correctness.
 * Note that this name can be a bit confusing, since there are two "scopes"
 * involved here:
 * - the Scope object itself
 * - the lifetime of this helper object
 * The "Scoped" in this class name refers to the latter, as it temporarily binds
 * a name within the scope of this helper's lifetime. */
template<typename T = void>
struct ScopedBinding {
    Scope<T> *scope = nullptr;
    typename Scope<T>::PushToken token;

    ScopedBinding() = default;

    ScopedBinding(Scope<T> &s, const std::string &n, T value)
        : scope(&s), token(scope->push(n, std::move(value))) {
    }

    ScopedBinding(bool condition, Scope<T> &s, const std::string &n, const T &value)
        : scope(condition ? &s : nullptr),
          token(condition ? scope->push(n, value) : typename Scope<T>::PushToken{}) {
    }

    bool bound() const {
        return scope != nullptr;
    }

    ~ScopedBinding() {
        if (scope) {
            scope->pop(token);
        }
    }

    // allow move but not copy
    ScopedBinding(const ScopedBinding &that) = delete;
    ScopedBinding(ScopedBinding &&that) noexcept
        : scope(that.scope),
          token(that.token) {
        // The move constructor must null out scope, so we don't try to pop it
        that.scope = nullptr;
    }

    void operator=(const ScopedBinding &that) = delete;
    void operator=(ScopedBinding &&that) = delete;
};

template<>
struct ScopedBinding<void> {
    Scope<> *scope;
    Scope<>::PushToken token;
    ScopedBinding(Scope<> &s, const std::string &n)
        : scope(&s), token(scope->push(n)) {
    }
    ScopedBinding(bool condition, Scope<> &s, const std::string &n)
        : scope(condition ? &s : nullptr),
          token(condition ? scope->push(n) : Scope<>::PushToken{}) {
    }
    ~ScopedBinding() {
        if (scope) {
            scope->pop(token);
        }
    }

    // allow move but not copy
    ScopedBinding(const ScopedBinding &that) = delete;
    ScopedBinding(ScopedBinding &&that) noexcept
        : scope(that.scope),
          token(that.token) {
        // The move constructor must null out scope, so we don't try to pop it
        that.scope = nullptr;
    }

    void operator=(const ScopedBinding &that) = delete;
    void operator=(ScopedBinding &&that) = delete;
};

}  // namespace Internal
}  // namespace Halide

#endif
