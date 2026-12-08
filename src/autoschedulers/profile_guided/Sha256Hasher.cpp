#include "Sha256Hasher.h"

#include <algorithm>
#include <cstring>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {
namespace {

struct Sha256State {
    uint32_t h[8];
};

constexpr Sha256State kSha256InitialState = {{
    0x6a09e667u,
    0xbb67ae85u,
    0x3c6ef372u,
    0xa54ff53au,
    0x510e527fu,
    0x9b05688cu,
    0x1f83d9abu,
    0x5be0cd19u,
}};

constexpr uint32_t kSha256RoundConstants[64] = {
    0x428a2f98u,
    0x71374491u,
    0xb5c0fbcfu,
    0xe9b5dba5u,
    0x3956c25bu,
    0x59f111f1u,
    0x923f82a4u,
    0xab1c5ed5u,
    0xd807aa98u,
    0x12835b01u,
    0x243185beu,
    0x550c7dc3u,
    0x72be5d74u,
    0x80deb1feu,
    0x9bdc06a7u,
    0xc19bf174u,
    0xe49b69c1u,
    0xefbe4786u,
    0x0fc19dc6u,
    0x240ca1ccu,
    0x2de92c6fu,
    0x4a7484aau,
    0x5cb0a9dcu,
    0x76f988dau,
    0x983e5152u,
    0xa831c66du,
    0xb00327c8u,
    0xbf597fc7u,
    0xc6e00bf3u,
    0xd5a79147u,
    0x06ca6351u,
    0x14292967u,
    0x27b70a85u,
    0x2e1b2138u,
    0x4d2c6dfcu,
    0x53380d13u,
    0x650a7354u,
    0x766a0abbu,
    0x81c2c92eu,
    0x92722c85u,
    0xa2bfe8a1u,
    0xa81a664bu,
    0xc24b8b70u,
    0xc76c51a3u,
    0xd192e819u,
    0xd6990624u,
    0xf40e3585u,
    0x106aa070u,
    0x19a4c116u,
    0x1e376c08u,
    0x2748774cu,
    0x34b0bcb5u,
    0x391c0cb3u,
    0x4ed8aa4au,
    0x5b9cca4fu,
    0x682e6ff3u,
    0x748f82eeu,
    0x78a5636fu,
    0x84c87814u,
    0x8cc70208u,
    0x90befffau,
    0xa4506cebu,
    0xbef9a3f7u,
    0xc67178f2u,
};

constexpr uint32_t rotr32(uint32_t x, uint32_t n) {
    return (x >> n) | (x << (32u - n));
}

constexpr uint32_t sha_ch(uint32_t x, uint32_t y, uint32_t z) {
    return (x & y) ^ (~x & z);
}

constexpr uint32_t sha_maj(uint32_t x, uint32_t y, uint32_t z) {
    return (x & y) ^ (x & z) ^ (y & z);
}

constexpr uint32_t big_sigma0(uint32_t x) {
    return rotr32(x, 2u) ^ rotr32(x, 13u) ^ rotr32(x, 22u);
}

constexpr uint32_t big_sigma1(uint32_t x) {
    return rotr32(x, 6u) ^ rotr32(x, 11u) ^ rotr32(x, 25u);
}

constexpr uint32_t small_sigma0(uint32_t x) {
    return rotr32(x, 7u) ^ rotr32(x, 18u) ^ (x >> 3u);
}

constexpr uint32_t small_sigma1(uint32_t x) {
    return rotr32(x, 17u) ^ rotr32(x, 19u) ^ (x >> 10u);
}

// Compresses one 64-byte big-endian message block into the 256-bit state `state[0..7]` in place.
constexpr void sha256_compress_block(uint32_t state[8], const uint8_t block[64]) {
    uint32_t w[64] = {};
    for (int t = 0; t < 16; ++t) {
        const int base = t * 4;
        w[t] = (static_cast<uint32_t>(block[base]) << 24u) |
               (static_cast<uint32_t>(block[base + 1]) << 16u) |
               (static_cast<uint32_t>(block[base + 2]) << 8u) |
               static_cast<uint32_t>(block[base + 3]);
    }
    for (int t = 16; t < 64; ++t) {
        w[t] = small_sigma1(w[t - 2]) + w[t - 7] + small_sigma0(w[t - 15]) + w[t - 16];
    }

    uint32_t a = state[0];
    uint32_t b = state[1];
    uint32_t c = state[2];
    uint32_t d = state[3];
    uint32_t e = state[4];
    uint32_t f = state[5];
    uint32_t g = state[6];
    uint32_t h = state[7];

    for (int t = 0; t < 64; ++t) {
        const uint32_t t1 = h + big_sigma1(e) + sha_ch(e, f, g) + kSha256RoundConstants[t] + w[t];
        const uint32_t t2 = big_sigma0(a) + sha_maj(a, b, c);
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }

    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
}

// Formats an 8-word big-endian SHA-256 state as a 64-character lowercase hex string.
std::string format_sha256_digest_hex(const uint32_t state[8]) {
    constexpr char kHexDigits[] = "0123456789abcdef";
    std::string hex(64, '0');
    for (int i = 0; i < 8; ++i) {
        const uint32_t word = state[i];
        for (int nib = 0; nib < 8; ++nib) {
            const uint32_t shift = static_cast<uint32_t>((7 - nib) * 4);
            hex[i * 8 + nib] = kHexDigits[(word >> shift) & 0x0fu];
        }
    }
    return hex;
}

// Evaluates single-block SHA-256 (`len < 56`) at compile time for NIST FIPS 180-4 self-tests.
constexpr Sha256State sha256_short_constexpr(const char *msg, size_t len) {
    Sha256State state = kSha256InitialState;
    uint8_t block[64] = {};
    for (size_t i = 0; i < len; ++i) {
        block[i] = static_cast<uint8_t>(msg[i]);
    }
    block[len] = 0x80u;
    const uint64_t bits = static_cast<uint64_t>(len) * 8ULL;
    for (int i = 0; i < 8; ++i) {
        block[56 + i] = static_cast<uint8_t>((bits >> (56 - 8 * i)) & 0xffu);
    }
    sha256_compress_block(state.h, block);
    return state;
}

constexpr Sha256State kEmptyVec = sha256_short_constexpr("", 0);
static_assert(kEmptyVec.h[0] == 0xe3b0c442u && kEmptyVec.h[1] == 0x98fc1c14u &&
                  kEmptyVec.h[2] == 0x9afbf4c8u && kEmptyVec.h[3] == 0x996fb924u &&
                  kEmptyVec.h[4] == 0x27ae41e4u && kEmptyVec.h[5] == 0x649b934cu &&
                  kEmptyVec.h[6] == 0xa495991bu && kEmptyVec.h[7] == 0x7852b855u,
              "FIPS 180-4 SHA-256 empty-string test vector mismatch");

constexpr Sha256State kAbcVec = sha256_short_constexpr("abc", 3);
static_assert(kAbcVec.h[0] == 0xba7816bfu && kAbcVec.h[1] == 0x8f01cfeau &&
                  kAbcVec.h[2] == 0x414140deu && kAbcVec.h[3] == 0x5dae2223u &&
                  kAbcVec.h[4] == 0xb00361a3u && kAbcVec.h[5] == 0x96177a9cu &&
                  kAbcVec.h[6] == 0xb410ff61u && kAbcVec.h[7] == 0xf20015adu,
              "FIPS 180-4 SHA-256 'abc' test vector mismatch");

}  // namespace

Sha256Hasher::Sha256Hasher() {
    reset();
}

void Sha256Hasher::reset() {
    for (int i = 0; i < 8; ++i) {
        state_[i] = kSha256InitialState.h[i];
    }
    std::memset(block_, 0, sizeof(block_));
    buffered_ = 0;
    total_bytes_ = 0;
}

void Sha256Hasher::update(const void *data, size_t size) {
    if (data == nullptr || size == 0) {
        return;
    }
    const auto *bytes = static_cast<const uint8_t *>(data);
    total_bytes_ += static_cast<uint64_t>(size);

    if (buffered_ > 0) {
        const size_t take = std::min<size_t>(size, 64u - buffered_);
        std::memcpy(block_ + buffered_, bytes, take);
        buffered_ += take;
        bytes += take;
        size -= take;
        if (buffered_ == 64u) {
            sha256_compress_block(state_, block_);
            buffered_ = 0;
        }
    }

    while (size >= 64u) {
        sha256_compress_block(state_, bytes);
        bytes += 64u;
        size -= 64u;
    }

    if (size > 0) {
        std::memcpy(block_, bytes, size);
        buffered_ = size;
    }
}

std::string Sha256Hasher::finalize_hex() {
    const uint64_t total_bits = total_bytes_ * 8ULL;
    block_[buffered_++] = 0x80u;

    if (buffered_ > 56u) {
        std::memset(block_ + buffered_, 0, 64u - buffered_);
        sha256_compress_block(state_, block_);
        buffered_ = 0;
    }

    std::memset(block_ + buffered_, 0, 56u - buffered_);
    for (int i = 0; i < 8; ++i) {
        block_[56 + i] = static_cast<uint8_t>((total_bits >> (56 - 8 * i)) & 0xffu);
    }
    sha256_compress_block(state_, block_);
    return format_sha256_digest_hex(state_);
}

std::string sha256_hex(const void *data, size_t size) {
    Sha256Hasher hasher;
    hasher.update(data, size);
    return hasher.finalize_hex();
}

std::string sha256_hex(const std::string &text) {
    return sha256_hex(text.data(), text.size());
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
