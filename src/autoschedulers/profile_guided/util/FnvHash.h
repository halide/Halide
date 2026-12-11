#ifndef HALIDE_PROFILE_GUIDED_UTIL_FNV_HASH_H
#define HALIDE_PROFILE_GUIDED_UTIL_FNV_HASH_H

// 64-bit FNV-1a streaming hasher shared by structural schedule hashing, fusion-group memoization,
// and subgraph isomorphism fingerprinting.

#include <cstdint>
#include <string>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

struct Fnv1a64 {
    static constexpr uint64_t kOffsetBasis = 14695981039346656037ULL;
    static constexpr uint64_t kPrime = 1099511628211ULL;

    uint64_t state = kOffsetBasis;

    void mix_byte(uint8_t b) {
        state ^= static_cast<uint64_t>(b);
        state *= kPrime;
    }

    void mix_bool(bool v) {
        mix_byte(v ? 1U : 0U);
    }

    void mix_i32(int32_t v) {
        const uint32_t u = static_cast<uint32_t>(v);
        for (int i = 0; i < 4; ++i) {
            mix_byte(static_cast<uint8_t>((u >> (i * 8)) & 0xffU));
        }
    }

    void mix_u64(uint64_t v) {
        for (int i = 0; i < 8; ++i) {
            mix_byte(static_cast<uint8_t>((v >> (i * 8)) & 0xffU));
        }
    }

    void mix_i64(int64_t v) {
        mix_u64(static_cast<uint64_t>(v));
    }

    void mix_str(const std::string &s) {
        mix_u64(static_cast<uint64_t>(s.size()));
        for (unsigned char c : s) {
            mix_byte(static_cast<uint8_t>(c));
        }
    }
};

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_UTIL_FNV_HASH_H
