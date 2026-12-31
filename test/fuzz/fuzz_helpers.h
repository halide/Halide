#ifndef HALIDE_FUZZ_HELPERS_H_
#define HALIDE_FUZZ_HELPERS_H_

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <type_traits>
#include <vector>

#define HALIDE_FUZZER_BACKEND_STDLIB 0
#define HALIDE_FUZZER_BACKEND_LIBFUZZER 1

#ifndef HALIDE_FUZZER_BACKEND
#error "HALIDE_FUZZER_BACKEND not defined. Set to either HALIDE_FUZZER_BACKEND_STDLIB or HALIDE_FUZZER_BACKEND_LIBFUZZER."
#endif

#if HALIDE_FUZZER_BACKEND == HALIDE_FUZZER_BACKEND_LIBFUZZER
#include "fuzzer/FuzzedDataProvider.h"  // IWYU pragma: export
#elif HALIDE_FUZZER_BACKEND == HALIDE_FUZZER_BACKEND_STDLIB
#include "halide_fuzz_main.h"  // IWYU pragma: export
#include <random>
#else
#error "HALIDE_FUZZER_BACKEND must be set to either HALIDE_FUZZER_BACKEND_STDLIB or HALIDE_FUZZER_BACKEND_LIBFUZZER."
#endif

namespace Halide {

#if HALIDE_FUZZER_BACKEND == HALIDE_FUZZER_BACKEND_STDLIB
class FuzzedDataProvider {
public:
    using RandomEngine = std::mt19937_64;
    using SeedType = RandomEngine::result_type;

    explicit FuzzedDataProvider(SeedType seed) : rng(seed) {
    }

    template<typename T>
    T ConsumeIntegral() {
        return static_cast<T>(rng());
    }

    template<typename T>
    T ConsumeIntegralInRange(T min, T max) {
        // If this proves too slow, there are smarter things we can do:
        // https://lemire.me/blog/2019/06/06/nearly-divisionless-random-integer-generation-on-various-systems/
        if (max <= min) {
            return min;
        }
        if constexpr (std::is_same_v<T, bool>) {
            return min == max ? min : ConsumeBool();
        } else {
            using U = std::make_unsigned_t<T>;
            const U range = static_cast<U>(max) - static_cast<U>(min);
            if (range == std::numeric_limits<U>::max()) {
                return static_cast<T>(rng());
            }
            const U offset = static_cast<U>(rng() % (static_cast<uint64_t>(range) + 1));
            return static_cast<T>(static_cast<U>(min) + offset);
        }
    }

    size_t remaining_bytes() const {
        return std::numeric_limits<size_t>::max();
    }

    bool ConsumeBool() {
        return rng() & 1;
    }

    template<typename T>
    auto PickValueInArray(T &array) -> decltype(auto) {
        return array[ConsumeIntegralInRange(static_cast<std::size_t>(0), std::size(array) - 1)];
    }

    template<typename T>
    auto PickValueInArray(const std::initializer_list<T> &list) -> decltype(auto) {
        return *(list.begin() + ConsumeIntegralInRange(static_cast<std::size_t>(0), std::size(list) - 1));
    }

private:
    RandomEngine rng;
};
#endif

class FuzzingContext : public FuzzedDataProvider {
public:
    using FuzzedDataProvider::FuzzedDataProvider;

    template<typename T>
    T PickValueInVector(const std::vector<T> &vec) {
        assert(!vec.empty());
        return vec[ConsumeIntegralInRange<std::size_t>(0, vec.size() - 1)];
    }

    auto operator()() -> decltype(auto) {
        return ConsumeIntegral<uint64_t>();
    }
};

}  // namespace Halide

#if HALIDE_FUZZER_BACKEND == HALIDE_FUZZER_BACKEND_LIBFUZZER
#define FUZZ_TEST(name, signature)                                            \
    static int name##_fuzz_test(signature);                                   \
    extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) { \
        FuzzingContext fdp(data, size);                                       \
        return name##_fuzz_test(fdp);                                         \
    }                                                                         \
    static int name##_fuzz_test(signature)
#elif HALIDE_FUZZER_BACKEND == HALIDE_FUZZER_BACKEND_STDLIB
#define FUZZ_TEST(name, signature)                              \
    static int name##_fuzz_test(signature);                     \
    int main(int argc, char **argv) {                           \
        return Halide::fuzz_main(argc, argv, name##_fuzz_test); \
    }                                                           \
    static int name##_fuzz_test(signature)
#endif

#endif  // HALIDE_FUZZ_HELPERS_H_
