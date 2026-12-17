#ifndef HALIDE_PROFILE_GUIDED_UTIL_FUNC_BIT_SET_H
#define HALIDE_PROFILE_GUIDED_UTIL_FUNC_BIT_SET_H

// Compact inline-first bitset over dense topological `FuncId`s (`0 .. N-1`).
// Stores up to 576 bits (9 x 64-bit words = 72 bytes) inline on the stack with zero heap
// allocations, spilling to `extra_words_` only when indices >= 576 are accessed.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <vector>

#if defined(_MSC_VER)
#include <intrin.h>
#endif

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

using FuncId = int32_t;
inline constexpr FuncId kInvalidFuncId = -1;

namespace detail {

inline size_t popcount64(uint64_t x) noexcept {
#if defined(__GNUC__) || defined(__clang__)
    return static_cast<size_t>(__builtin_popcountll(x));
#else
    x = x - ((x >> 1) & 0x5555555555555555ULL);
    x = (x & 0x3333333333333333ULL) + ((x >> 2) & 0x3333333333333333ULL);
    x = (x + (x >> 4)) & 0x0F0F0F0F0F0F0F0FULL;
    return static_cast<size_t>((x * 0x0101010101010101ULL) >> 56);
#endif
}

// Precondition: `x != 0`.
inline unsigned ctz64(uint64_t x) noexcept {
#if defined(__GNUC__) || defined(__clang__)
    return static_cast<unsigned>(__builtin_ctzll(x));
#elif defined(_MSC_VER) && (defined(_M_X64) || defined(_M_ARM64))
    unsigned long idx = 0;
    _BitScanForward64(&idx, x);
    return static_cast<unsigned>(idx);
#else
    unsigned n = 0;
    while ((x & 1ULL) == 0ULL) {
        x >>= 1;
        ++n;
    }
    return n;
#endif
}

// Precondition: `x != 0`.
inline unsigned clz64(uint64_t x) noexcept {
#if defined(__GNUC__) || defined(__clang__)
    return static_cast<unsigned>(__builtin_clzll(x));
#elif defined(_MSC_VER) && (defined(_M_X64) || defined(_M_ARM64))
    unsigned long idx = 0;
    _BitScanReverse64(&idx, x);
    return 63U - static_cast<unsigned>(idx);
#else
    unsigned n = 0;
    for (uint64_t mask = uint64_t{1} << 63; (x & mask) == 0ULL; mask >>= 1) {
        ++n;
    }
    return n;
#endif
}

}  // namespace detail

class FuncBitSet {
public:
    static constexpr size_t kInlineWords = 9;
    static constexpr size_t kBitsPerWord = 64;
    static constexpr size_t kInlineBits = kInlineWords * kBitsPerWord;

    FuncBitSet() = default;

    explicit FuncBitSet(size_t num_bits) {
        if (num_bits > kInlineBits) {
            const size_t extra_bits = num_bits - kInlineBits;
            extra_words_.assign((extra_bits + kBitsPerWord - 1) / kBitsPerWord, 0ULL);
        }
    }

    static FuncBitSet all(size_t num_bits) {
        FuncBitSet bs(num_bits);
        const size_t full_words = num_bits / kBitsPerWord;
        const size_t rem_bits = num_bits % kBitsPerWord;
        for (size_t w = 0; w < full_words; ++w) {
            bs.word_mut(w) = ~uint64_t{0};
        }
        if (rem_bits > 0) {
            bs.word_mut(full_words) = (uint64_t{1} << rem_bits) - 1ULL;
        }
        return bs;
    }

    void clear() {
        inline_words_.fill(0ULL);
        extra_words_.clear();
    }

    void set(int id) {
        if (id < 0) {
            return;
        }
        const size_t u = static_cast<size_t>(id);
        const size_t w = u / kBitsPerWord;
        const uint64_t mask = uint64_t{1} << (u % kBitsPerWord);
        if (w < kInlineWords) {
            inline_words_[w] |= mask;
            return;
        }
        const size_t ew = w - kInlineWords;
        if (ew >= extra_words_.size()) {
            extra_words_.resize(ew + 1, 0ULL);
        }
        extra_words_[ew] |= mask;
    }

    void reset(int id) {
        if (id < 0) {
            return;
        }
        const size_t u = static_cast<size_t>(id);
        const size_t w = u / kBitsPerWord;
        const uint64_t mask = uint64_t{1} << (u % kBitsPerWord);
        if (w < kInlineWords) {
            inline_words_[w] &= ~mask;
            return;
        }
        const size_t ew = w - kInlineWords;
        if (ew < extra_words_.size()) {
            extra_words_[ew] &= ~mask;
        }
    }

    bool test(int id) const {
        if (id < 0) {
            return false;
        }
        const size_t u = static_cast<size_t>(id);
        const size_t w = u / kBitsPerWord;
        const uint64_t mask = uint64_t{1} << (u % kBitsPerWord);
        if (w < kInlineWords) {
            return (inline_words_[w] & mask) != 0ULL;
        }
        const size_t ew = w - kInlineWords;
        return ew < extra_words_.size() && (extra_words_[ew] & mask) != 0ULL;
    }

    bool any() const {
        for (uint64_t w : inline_words_) {
            if (w != 0ULL) {
                return true;
            }
        }
        for (uint64_t w : extra_words_) {
            if (w != 0ULL) {
                return true;
            }
        }
        return false;
    }

    bool empty() const {
        return !any();
    }

    size_t count() const {
        size_t total = 0;
        for (uint64_t w : inline_words_) {
            total += detail::popcount64(w);
        }
        for (uint64_t w : extra_words_) {
            total += detail::popcount64(w);
        }
        return total;
    }

    FuncBitSet &operator|=(const FuncBitSet &other) {
        for (size_t i = 0; i < kInlineWords; ++i) {
            inline_words_[i] |= other.inline_words_[i];
        }
        if (!other.extra_words_.empty()) {
            if (extra_words_.size() < other.extra_words_.size()) {
                extra_words_.resize(other.extra_words_.size(), 0ULL);
            }
            for (size_t i = 0; i < other.extra_words_.size(); ++i) {
                extra_words_[i] |= other.extra_words_[i];
            }
        }
        return *this;
    }

    FuncBitSet &operator&=(const FuncBitSet &other) {
        for (size_t i = 0; i < kInlineWords; ++i) {
            inline_words_[i] &= other.inline_words_[i];
        }
        const size_t common = (std::min)(extra_words_.size(), other.extra_words_.size());
        for (size_t i = 0; i < common; ++i) {
            extra_words_[i] &= other.extra_words_[i];
        }
        extra_words_.resize(common);
        return *this;
    }

    FuncBitSet &operator-=(const FuncBitSet &other) {
        for (size_t i = 0; i < kInlineWords; ++i) {
            inline_words_[i] &= ~other.inline_words_[i];
        }
        const size_t common = (std::min)(extra_words_.size(), other.extra_words_.size());
        for (size_t i = 0; i < common; ++i) {
            extra_words_[i] &= ~other.extra_words_[i];
        }
        return *this;
    }

    bool operator==(const FuncBitSet &other) const {
        if (inline_words_ != other.inline_words_) {
            return false;
        }
        const size_t common = (std::min)(extra_words_.size(), other.extra_words_.size());
        for (size_t i = 0; i < common; ++i) {
            if (extra_words_[i] != other.extra_words_[i]) {
                return false;
            }
        }
        for (size_t i = common; i < extra_words_.size(); ++i) {
            if (extra_words_[i] != 0ULL) {
                return false;
            }
        }
        for (size_t i = common; i < other.extra_words_.size(); ++i) {
            if (other.extra_words_[i] != 0ULL) {
                return false;
            }
        }
        return true;
    }

    bool operator!=(const FuncBitSet &other) const {
        return !(*this == other);
    }

    friend FuncBitSet operator|(FuncBitSet lhs, const FuncBitSet &rhs) {
        lhs |= rhs;
        return lhs;
    }

    friend FuncBitSet operator&(FuncBitSet lhs, const FuncBitSet &rhs) {
        lhs &= rhs;
        return lhs;
    }

    friend FuncBitSet operator-(FuncBitSet lhs, const FuncBitSet &rhs) {
        lhs -= rhs;
        return lhs;
    }

    // Iterates set `FuncId`s in ascending topological order (`0 -> N-1`).
    // If `fn(FuncId)` returns `bool`, returning `false` stops early.
    template<typename Fn>
    void for_each(Fn &&fn) const {
        constexpr bool kReturnsBool = std::is_same_v<decltype(fn(FuncId{0})), bool>;
        for (size_t w = 0; w < kInlineWords; ++w) {
            uint64_t word = inline_words_[w];
            const FuncId base = static_cast<FuncId>(w * kBitsPerWord);
            while (word != 0ULL) {
                const FuncId id = base + static_cast<FuncId>(detail::ctz64(word));
                if constexpr (kReturnsBool) {
                    if (!fn(id)) {
                        return;
                    }
                } else {
                    fn(id);
                }
                word &= (word - 1ULL);
            }
        }
        for (size_t ew = 0; ew < extra_words_.size(); ++ew) {
            uint64_t word = extra_words_[ew];
            const FuncId base = static_cast<FuncId>((kInlineWords + ew) * kBitsPerWord);
            while (word != 0ULL) {
                const FuncId id = base + static_cast<FuncId>(detail::ctz64(word));
                if constexpr (kReturnsBool) {
                    if (!fn(id)) {
                        return;
                    }
                } else {
                    fn(id);
                }
                word &= (word - 1ULL);
            }
        }
    }

    // Iterates set `FuncId`s in descending reverse-topological order (`N-1 -> 0`).
    // If `fn(FuncId)` returns `bool`, returning `false` stops early.
    template<typename Fn>
    void for_each_reverse(Fn &&fn) const {
        constexpr bool kReturnsBool = std::is_same_v<decltype(fn(FuncId{0})), bool>;
        for (size_t ew = extra_words_.size(); ew-- > 0;) {
            uint64_t word = extra_words_[ew];
            const FuncId base = static_cast<FuncId>((kInlineWords + ew) * kBitsPerWord);
            while (word != 0ULL) {
                const unsigned bit = 63U - detail::clz64(word);
                const FuncId id = base + static_cast<FuncId>(bit);
                if constexpr (kReturnsBool) {
                    if (!fn(id)) {
                        return;
                    }
                } else {
                    fn(id);
                }
                word ^= (uint64_t{1} << bit);
            }
        }
        for (size_t w = kInlineWords; w-- > 0;) {
            uint64_t word = inline_words_[w];
            const FuncId base = static_cast<FuncId>(w * kBitsPerWord);
            while (word != 0ULL) {
                const unsigned bit = 63U - detail::clz64(word);
                const FuncId id = base + static_cast<FuncId>(bit);
                if constexpr (kReturnsBool) {
                    if (!fn(id)) {
                        return;
                    }
                } else {
                    fn(id);
                }
                word ^= (uint64_t{1} << bit);
            }
        }
    }

private:
    uint64_t &word_mut(size_t w) {
        if (w < kInlineWords) {
            return inline_words_[w];
        }
        return extra_words_[w - kInlineWords];
    }

    std::array<uint64_t, kInlineWords> inline_words_{};
    std::vector<uint64_t> extra_words_;
};

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_UTIL_FUNC_BIT_SET_H
