#include <cmath>
#include <functional>
#include <new>

#include "Expr.h"
#include "IROperator.h"  // for lossless_cast()

namespace Halide {
namespace Internal {

namespace {

struct SmallConstPool {
    static constexpr int64_t kInt32Min = -64;
    static constexpr int64_t kInt32Max = 256;
    static constexpr int64_t kInt64Min = -16;
    static constexpr int64_t kInt64Max = 64;
    static constexpr int64_t kSmallSignedMin = -16;
    static constexpr int64_t kSmallSignedMax = 32;
    static constexpr uint64_t kSmallUnsignedMax = 16;

    IntImm int32_vals[kInt32Max - kInt32Min + 1];
    IntImm int64_vals[kInt64Max - kInt64Min + 1];
    IntImm int16_vals[kSmallSignedMax - kSmallSignedMin + 1];
    IntImm int8_vals[kSmallSignedMax - kSmallSignedMin + 1];

    UIntImm uint1_vals[2];
    UIntImm uint8_vals[kSmallUnsignedMax + 1];
    UIntImm uint16_vals[kSmallUnsignedMax + 1];
    UIntImm uint32_vals[kSmallUnsignedMax + 1];
    UIntImm uint64_vals[kSmallUnsignedMax + 1];

    FloatImm float32_vals[3];  // -1.0f, +0.0f, 1.0f
    FloatImm float64_vals[3];  // -1.0, +0.0, 1.0

    static void init_int(IntImm &node, Type t, int64_t v) {
        node.ref_count.mark_immortal();
        node.type = t;
        node.value = v;
        node.set_hash((uint32_t)((((uint64_t)v) * 0x9e3779b97f4a7c15ULL) >> 32));
    }

    static void init_uint(UIntImm &node, Type t, uint64_t v) {
        node.ref_count.mark_immortal();
        node.type = t;
        node.value = v;
        node.set_hash((uint32_t)((v * 0x9e3779b97f4a7c15ULL) >> 32));
    }

    static void init_float(FloatImm &node, Type t, double v) {
        node.ref_count.mark_immortal();
        node.type = t;
        node.value = v;
        node.set_hash((uint32_t)std::hash<double>{}(v));
    }

    SmallConstPool() {
        for (int64_t v = kInt32Min; v <= kInt32Max; ++v) {
            init_int(int32_vals[v - kInt32Min], Int(32), v);
        }
        for (int64_t v = kInt64Min; v <= kInt64Max; ++v) {
            init_int(int64_vals[v - kInt64Min], Int(64), v);
        }
        for (int64_t v = kSmallSignedMin; v <= kSmallSignedMax; ++v) {
            init_int(int16_vals[v - kSmallSignedMin], Int(16), v);
            init_int(int8_vals[v - kSmallSignedMin], Int(8), v);
        }
        init_uint(uint1_vals[0], UInt(1), 0);
        init_uint(uint1_vals[1], UInt(1), 1);
        for (uint64_t v = 0; v <= kSmallUnsignedMax; ++v) {
            init_uint(uint8_vals[v], UInt(8), v);
            init_uint(uint16_vals[v], UInt(16), v);
            init_uint(uint32_vals[v], UInt(32), v);
            init_uint(uint64_vals[v], UInt(64), v);
        }
        init_float(float32_vals[0], Float(32), -1.0);
        init_float(float32_vals[1], Float(32), 0.0);
        init_float(float32_vals[2], Float(32), 1.0);
        init_float(float64_vals[0], Float(64), -1.0);
        init_float(float64_vals[1], Float(64), 0.0);
        init_float(float64_vals[2], Float(64), 1.0);
    }
};

const SmallConstPool &small_const_pool() {
    // Construct in immortal static storage without registering a destructor
    // so static Exprs in other TUs cannot observe a destroyed pool at exit.
    alignas(SmallConstPool) static unsigned char storage[sizeof(SmallConstPool)];
    static const SmallConstPool *const pool = ::new (storage) SmallConstPool();
    return *pool;
}

}  // namespace

const char *IRNodeType_string(IRNodeType type) {
    switch (type) {
#define HALIDE_NODE_NAME_CASE(T)          \
    case Halide::Internal::IRNodeType::T: \
        return #T;

        HALIDE_FOR_EACH_IR_NODE(HALIDE_NODE_NAME_CASE)
#undef HALIDE_NODE_NAME_CASE

    default:
        unknown_node_type_error(type);
    }
}

void unknown_node_type_error(IRNodeType type) {
    internal_error << "Unknown IRNodeType: " << (int)type << "\n";
}

const IntImm *IntImm::make(Type t, int64_t value) {
    internal_assert(t.is_int() && t.is_scalar())
        << "IntImm must be a scalar Int\n";
    internal_assert(t.bits() >= 1 && t.bits() <= 64)
        << "IntImm must have between 1 and 64 bits: " << t << "\n";

    // Normalize the value by dropping the high bits.
    // Since left-shift of negative value is UB in C++, cast to uint64 first;
    // it's unlikely any compilers we care about will misbehave, but UBSan will complain.
    value = (int64_t)(((uint64_t)value) << (64 - t.bits()));

    // Then sign-extending to get them back
    value >>= (64 - t.bits());

    switch (t.bits()) {
    case 32:
        if (value >= SmallConstPool::kInt32Min && value <= SmallConstPool::kInt32Max) {
            return &small_const_pool().int32_vals[value - SmallConstPool::kInt32Min];
        }
        break;
    case 64:
        if (value >= SmallConstPool::kInt64Min && value <= SmallConstPool::kInt64Max) {
            return &small_const_pool().int64_vals[value - SmallConstPool::kInt64Min];
        }
        break;
    case 16:
        if (value >= SmallConstPool::kSmallSignedMin && value <= SmallConstPool::kSmallSignedMax) {
            return &small_const_pool().int16_vals[value - SmallConstPool::kSmallSignedMin];
        }
        break;
    case 8:
        if (value >= SmallConstPool::kSmallSignedMin && value <= SmallConstPool::kSmallSignedMax) {
            return &small_const_pool().int8_vals[value - SmallConstPool::kSmallSignedMin];
        }
        break;
    default:
        break;
    }

    IntImm *node = new IntImm;
    node->type = t;
    node->value = value;
    // Small values are extremely common, so a hash that just slices up the
    // bits of the value (like combine_hash below) would put all the entropy
    // for those in the low bits, which get discarded by set_hash. Multiply
    // by a large odd constant and keep the high bits instead, which mixes
    // in the low bits of the value even when the value itself is small.
    node->set_hash((uint32_t)((((uint64_t)value) * 0x9e3779b97f4a7c15ULL) >> 32));
    return node;
}

const UIntImm *UIntImm::make(Type t, uint64_t value) {
    internal_assert(t.is_uint() && t.is_scalar())
        << "UIntImm must be a scalar UInt\n";
    internal_assert(t.bits() >= 1 && t.bits() <= 64)
        << "UIntImm must have between 1 and 64 bits " << t << "\n";

    // Normalize the value by dropping the high bits
    value <<= (64 - t.bits());
    value >>= (64 - t.bits());

    switch (t.bits()) {
    case 1:
        return &small_const_pool().uint1_vals[value];
    case 8:
        if (value <= SmallConstPool::kSmallUnsignedMax) {
            return &small_const_pool().uint8_vals[value];
        }
        break;
    case 16:
        if (value <= SmallConstPool::kSmallUnsignedMax) {
            return &small_const_pool().uint16_vals[value];
        }
        break;
    case 32:
        if (value <= SmallConstPool::kSmallUnsignedMax) {
            return &small_const_pool().uint32_vals[value];
        }
        break;
    case 64:
        if (value <= SmallConstPool::kSmallUnsignedMax) {
            return &small_const_pool().uint64_vals[value];
        }
        break;
    default:
        break;
    }

    UIntImm *node = new UIntImm;
    node->type = t;
    node->value = value;
    // See the comment in IntImm::make about why we multiply rather than
    // just slicing up the bits of the value.
    node->set_hash((uint32_t)((value * 0x9e3779b97f4a7c15ULL) >> 32));
    return node;
}

const FloatImm *FloatImm::make(Type t, double value) {
    internal_assert(t.is_float() && t.is_scalar())
        << "FloatImm must be a scalar Float\n";
    switch (t.bits()) {
    case 16:
        if (t.is_bfloat()) {
            value = (double)((bfloat16_t)value);
        } else {
            value = (double)((float16_t)value);
        }
        break;
    case 32:
        value = (float)value;
        if (value == 0.0 && !std::signbit(value)) {
            return &small_const_pool().float32_vals[1];
        } else if (value == 1.0) {
            return &small_const_pool().float32_vals[2];
        } else if (value == -1.0) {
            return &small_const_pool().float32_vals[0];
        }
        break;
    case 64:
        if (value == 0.0 && !std::signbit(value)) {
            return &small_const_pool().float64_vals[1];
        } else if (value == 1.0) {
            return &small_const_pool().float64_vals[2];
        } else if (value == -1.0) {
            return &small_const_pool().float64_vals[0];
        }
        break;
    default:
        internal_error << "FloatImm must be 16, 32, or 64-bit\n";
    }

    FloatImm *node = new FloatImm;
    node->type = t;
    node->value = value;
    node->set_hash((uint32_t)std::hash<double>{}(node->value));
    return node;
}

const StringImm *StringImm::make(const std::string &val) {
    StringImm *node = new StringImm;
    node->type = type_of<const char *>();
    node->value = val;
    node->set_hash((uint32_t)std::hash<std::string>{}(val));
    return node;
}

/** Check if for_type executes for loop iterations in parallel and unordered. */
bool is_unordered_parallel(ForType for_type) {
    return (for_type == ForType::Parallel ||
            for_type == ForType::GPUBlock ||
            for_type == ForType::GPUThread);
}

/** Returns true if for_type executes for loop iterations in parallel. */
bool is_parallel(ForType for_type) {
    return (is_unordered_parallel(for_type) ||
            is_vectorized(for_type) ||
            for_type == ForType::GPULane);
}

bool is_vectorized(ForType for_type) {
    return (for_type == ForType::Vectorized ||
            for_type == ForType::VectorizedSWAR);
}

/** Returns true if for_type is GPUBlock, GPUThread, or GPULane. */
bool is_gpu(ForType for_type) {
    return (for_type == ForType::GPUBlock ||
            for_type == ForType::GPUThread ||
            for_type == ForType::GPULane);
}

}  // namespace Internal

Range::Range(const Expr &min_in, const Expr &extent_in)
    : min(lossless_cast(Int(32), min_in)), extent(lossless_cast(Int(32), extent_in)) {
    if (min_in.defined() && !min.defined()) {
        user_error << "Range min is not representable as an int32: " << min_in;
    }
    if (extent_in.defined() && !extent.defined()) {
        user_error << "Range extent is not representable as an int32: " << extent_in;
    }
}

}  // namespace Halide
