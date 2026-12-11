#ifndef HALIDE_PROFILE_GUIDED_UTIL_SCALAR_TYPE_H
#define HALIDE_PROFILE_GUIDED_UTIL_SCALAR_TYPE_H

// Type-safe scalar read/write and Parameter binding helpers over `halide_type_t` / `Halide::Type`.
// Centralizes the `std::memcpy` and bit-width dispatch shared by `runner/Bindings`,
// `runner/Protocol`, and `search/Verifier`.

#include "HalidePlugin.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>
#include <type_traits>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

template<typename T>
inline T load_typed(const uint8_t *src) {
    static_assert(std::is_trivially_copyable_v<T>);
    T v{};
    std::memcpy(&v, src, sizeof(v));
    return v;
}

template<typename T>
inline void store_typed(uint8_t *dst, T v) {
    static_assert(std::is_trivially_copyable_v<T>);
    std::memcpy(dst, &v, sizeof(v));
}

// Loads a signed 8/16/32/64-bit integer element widened to `int64_t`; false for other widths.
inline bool load_widened_int(int bits, const uint8_t *ptr, int64_t *out) {
    switch (bits) {
    case 8:
        *out = load_typed<int8_t>(ptr);
        return true;
    case 16:
        *out = load_typed<int16_t>(ptr);
        return true;
    case 32:
        *out = load_typed<int32_t>(ptr);
        return true;
    case 64:
        *out = load_typed<int64_t>(ptr);
        return true;
    default:
        return false;
    }
}

// Loads an unsigned 8/16/32/64-bit integer element widened to `uint64_t`; false for other widths.
inline bool load_widened_uint(int bits, const uint8_t *ptr, uint64_t *out) {
    switch (bits) {
    case 8:
        *out = load_typed<uint8_t>(ptr);
        return true;
    case 16:
        *out = load_typed<uint16_t>(ptr);
        return true;
    case 32:
        *out = load_typed<uint32_t>(ptr);
        return true;
    case 64:
        *out = load_typed<uint64_t>(ptr);
        return true;
    default:
        return false;
    }
}

// Stores a scalar value into `dst` according to `ht` (using `bool_val` for uint1, `int_val`
// for int/uint, `flt_val` for float16/bfloat16/float/double, and zero-filling unknown types).
inline void store_halide_element(uint8_t *dst,
                                 const halide_type_t &ht,
                                 int64_t int_val,
                                 double flt_val,
                                 bool bool_val) {
    if (ht.code == halide_type_uint) {
        switch (ht.bits) {
        case 1:
            store_typed<uint8_t>(dst, bool_val ? 1 : 0);
            return;
        case 8:
            store_typed<uint8_t>(dst, static_cast<uint8_t>(int_val));
            return;
        case 16:
            store_typed<uint16_t>(dst, static_cast<uint16_t>(int_val));
            return;
        case 32:
            store_typed<uint32_t>(dst, static_cast<uint32_t>(int_val));
            return;
        case 64:
            store_typed<uint64_t>(dst, static_cast<uint64_t>(int_val));
            return;
        default:
            break;
        }
    } else if (ht.code == halide_type_int) {
        switch (ht.bits) {
        case 8:
            store_typed<int8_t>(dst, static_cast<int8_t>(int_val));
            return;
        case 16:
            store_typed<int16_t>(dst, static_cast<int16_t>(int_val));
            return;
        case 32:
            store_typed<int32_t>(dst, static_cast<int32_t>(int_val));
            return;
        case 64:
            store_typed<int64_t>(dst, int_val);
            return;
        default:
            break;
        }
    } else if (ht.code == halide_type_bfloat && ht.bits == 16) {
        store_typed<uint16_t>(dst, bfloat16_t(static_cast<float>(flt_val)).to_bits());
        return;
    } else if (ht.code == halide_type_float) {
        switch (ht.bits) {
        case 16:
            store_typed<uint16_t>(dst, float16_t(static_cast<float>(flt_val)).to_bits());
            return;
        case 32:
            store_typed<float>(dst, static_cast<float>(flt_val));
            return;
        case 64:
            store_typed<double>(dst, flt_val);
            return;
        default:
            break;
        }
    }
    std::memset(dst, 0, (std::max)(1, ht.bytes()));
}

// Extracts the currently bound scalar value of `p` into a `halide_scalar_value_t`.
inline halide_scalar_value_t extract_scalar_value(const Parameter &p) {
    halide_scalar_value_t sv{};
    const Type t = p.type();
    if (t.is_bool()) {
        sv.u.b = p.scalar<bool>();
    } else if (t.is_int()) {
        switch (t.bits()) {
        case 8:
            sv.u.i8 = p.scalar<int8_t>();
            break;
        case 16:
            sv.u.i16 = p.scalar<int16_t>();
            break;
        case 32:
            sv.u.i32 = p.scalar<int32_t>();
            break;
        case 64:
            sv.u.i64 = p.scalar<int64_t>();
            break;
        default:
            break;
        }
    } else if (t.is_uint()) {
        switch (t.bits()) {
        case 8:
            sv.u.u8 = p.scalar<uint8_t>();
            break;
        case 16:
            sv.u.u16 = p.scalar<uint16_t>();
            break;
        case 32:
            sv.u.u32 = p.scalar<uint32_t>();
            break;
        case 64:
            sv.u.u64 = p.scalar<uint64_t>();
            break;
        default:
            break;
        }
    } else if (t.is_bfloat()) {
        sv.u.u16 = p.scalar<bfloat16_t>().to_bits();
    } else if (t.is_float()) {
        switch (t.bits()) {
        case 16:
            sv.u.u16 = p.scalar<float16_t>().to_bits();
            break;
        case 32:
            sv.u.f32 = p.scalar<float>();
            break;
        case 64:
            sv.u.f64 = p.scalar<double>();
            break;
        default:
            break;
        }
    } else if (t.is_handle()) {
        sv.u.u64 = p.scalar<uint64_t>();
    }
    return sv;
}

// Binds a numeric value onto scalar `Parameter` `p`, clamping to the parameter's integer range
// when `clamp_to_range` is true (used for default bindings) or truncating directly (wire decode).
inline void bind_scalar_parameter(Parameter &p,
                                  int64_t vi,
                                  uint64_t vu,
                                  double vd,
                                  bool clamp_to_range = true) {
    const Type t = p.type();
    halide_scalar_value_t sv{};
    if (t.is_bool()) {
        sv.u.b = (vu != 0);
    } else if (t.is_int()) {
        switch (t.bits()) {
        case 8:
            sv.u.i8 = static_cast<int8_t>(clamp_to_range ? std::clamp<int64_t>(vi, -128, 127) : vi);
            break;
        case 16:
            sv.u.i16 = static_cast<int16_t>(clamp_to_range ? std::clamp<int64_t>(vi, -32768, 32767) : vi);
            break;
        case 32:
            sv.u.i32 = static_cast<int32_t>(
                clamp_to_range ?
                    std::clamp<int64_t>(vi, (std::numeric_limits<int32_t>::min)(), (std::numeric_limits<int32_t>::max)()) :
                    vi);
            break;
        case 64:
            sv.u.i64 = vi;
            break;
        default:
            return;
        }
    } else if (t.is_uint()) {
        switch (t.bits()) {
        case 8:
            sv.u.u8 = static_cast<uint8_t>(clamp_to_range ? (std::min<uint64_t>)(vu, 255) : vu);
            break;
        case 16:
            sv.u.u16 = static_cast<uint16_t>(clamp_to_range ? (std::min<uint64_t>)(vu, 65535) : vu);
            break;
        case 32:
            sv.u.u32 = static_cast<uint32_t>(clamp_to_range ? (std::min<uint64_t>)(vu, 0xffffffffULL) : vu);
            break;
        case 64:
            sv.u.u64 = vu;
            break;
        default:
            return;
        }
    } else if (t.is_bfloat()) {
        sv.u.u16 = bfloat16_t(static_cast<float>(vd)).to_bits();
    } else if (t.is_float()) {
        switch (t.bits()) {
        case 16:
            sv.u.u16 = float16_t(static_cast<float>(vd)).to_bits();
            break;
        case 32:
            sv.u.f32 = static_cast<float>(vd);
            break;
        case 64:
            sv.u.f64 = vd;
            break;
        default:
            return;
        }
    } else if (t.is_handle()) {
        sv.u.u64 = 0;
    } else {
        return;
    }
    p.set_scalar(t, sv);
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_UTIL_SCALAR_TYPE_H
