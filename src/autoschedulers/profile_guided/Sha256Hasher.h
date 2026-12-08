#ifndef HALIDE_PROFILE_GUIDED_SHA256_HASHER_H
#define HALIDE_PROFILE_GUIDED_SHA256_HASHER_H

#include <cstddef>
#include <cstdint>
#include <string>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

class Sha256Hasher {
    uint32_t state_[8];
    uint8_t block_[64] = {};
    size_t buffered_ = 0;
    uint64_t total_bytes_ = 0;

public:
    Sha256Hasher();

    void reset();
    void update(const void *data, size_t size);
    void update(const std::string &text) {
        update(text.data(), text.size());
    }
    std::string finalize_hex();
};

// Dependency-free FIPS 180-4 SHA-256 digest in lowercase hex (64 characters).
std::string sha256_hex(const void *data, size_t size);
std::string sha256_hex(const std::string &text);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_SHA256_HASHER_H
