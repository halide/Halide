#include "CodeGen_Internal.h"

#include <mutex>
#include <set>

#include "CSE.h"
#include "CodeGen_LLVM.h"
#include "Debug.h"
#include "IRMutator.h"
#include "IROperator.h"
#include "IntegerDivisionTable.h"
#include "LLVM_Headers.h"
#include "Simplify.h"
#include "Util.h"
#include "runtime/constants.h"

namespace Halide {
namespace Internal {

using std::string;

using namespace llvm;

llvm::Type *get_vector_element_type(llvm::Type *t) {
    if (t->isVectorTy()) {
        return dyn_cast<llvm::VectorType>(t)->getElementType();
    } else {
        return t;
    }
}

// Returns true if the given function name is one of the Halide runtime
// functions that takes a user_context pointer as its first parameter.
bool function_takes_user_context(const std::string &name) {
    static const char *user_context_runtime_funcs[] = {
        "halide_buffer_copy",
        "halide_copy_to_host",
        "halide_copy_to_device",
        "halide_current_time_ns",
        "halide_debug_to_file",
        "halide_device_free",
        "halide_device_host_nop_free",
        "halide_device_free_as_destructor",
        "halide_device_and_host_free",
        "halide_device_and_host_free_as_destructor",
        "halide_device_malloc",
        "halide_device_and_host_malloc",
        "halide_device_check_alignment",
        "halide_device_sync",
        "halide_device_sync_global",
        "halide_do_par_for",
        "halide_do_loop_task",
        "halide_do_task",
        "halide_do_async_consumer",
        "halide_error",
        "halide_free",
        "halide_malloc",
        "halide_print",
        "halide_profiler_memory_allocate",
        "halide_profiler_memory_free",
        "halide_profiler_instance_start",
        "halide_profiler_instance_end",
        "halide_profiler_stack_peak_update",
        "halide_spawn_thread",
        "halide_device_release",
        "halide_start_clock",
        "halide_trace",
        "halide_trace_helper",
        "halide_memoization_cache_lookup",
        "halide_memoization_cache_store",
        "halide_memoization_cache_release",
        "halide_cuda_run",
        "halide_opencl_run",
        "halide_metal_run",
        "halide_d3d12compute_run",
        "halide_vulkan_run",
        "halide_webgpu_run",
        "halide_msan_annotate_buffer_is_initialized_as_destructor",
        "halide_msan_annotate_buffer_is_initialized",
        "halide_msan_annotate_memory_is_initialized",
        "halide_msan_check_buffer_is_initialized",
        "halide_msan_check_memory_is_initialized",
        "halide_hexagon_initialize_kernels",
        "halide_hexagon_run",
        "halide_hexagon_device_release",
        "halide_hexagon_get_module_state",
        "halide_hexagon_power_hvx_on",
        "halide_hexagon_power_hvx_on_mode",
        "halide_hexagon_power_hvx_on_perf",
        "halide_hexagon_power_hvx_off",
        "halide_hexagon_power_hvx_off_as_destructor",
        "halide_qurt_hvx_lock",
        "halide_qurt_hvx_unlock",
        "halide_qurt_hvx_unlock_as_destructor",
        "halide_vtcm_malloc",
        "halide_vtcm_free",
        "halide_cuda_initialize_kernels",
        "halide_opencl_initialize_kernels",
        "halide_metal_initialize_kernels",
        "halide_d3d12compute_initialize_kernels",
        "halide_vulkan_initialize_kernels",
        "halide_webgpu_initialize_kernels",
        "halide_get_gpu_device",
        "_halide_buffer_crop",
        "_halide_buffer_retire_crop_after_extern_stage",
        "_halide_buffer_retire_crops_after_extern_stage",
        "_halide_hexagon_do_par_for",
    };
    for (const char *user_context_runtime_func : user_context_runtime_funcs) {
        if (name == user_context_runtime_func) {
            return true;
        }
    }
    // The error functions all take a user context
    return starts_with(name, "halide_error_");
}

bool can_allocation_fit_on_stack(int64_t size) {
    user_assert(size > 0) << "Allocation size should be a positive number\n";
    return (size <= (int64_t)Runtime::Internal::Constants::maximum_stack_allocation_bytes);
}

Expr lower_int_uint_div(const Expr &a, const Expr &b, bool round_to_zero) {
    // Detect if it's a small int division
    internal_assert(a.type() == b.type());
    auto const_int_divisor = as_const_int(b);
    auto const_uint_divisor = as_const_uint(b);

    Type t = a.type();
    internal_assert(!t.is_float())
        << "lower_int_uint_div is not meant to handle floating-point case.\n";

    if (auto shift_amount = is_const_power_of_two_integer(b)) {
        if (round_to_zero) {
            Expr result = a;
            // Normally a right-shift isn't right for division rounding to
            // zero. It does the wrong thing for negative values. Add a fudge so
            // that a right-shift becomes correct.
            result += (result >> (t.bits() - 1)) & (b - 1);
            return result >> *shift_amount;
        } else {
            return a >> make_const(UInt(a.type().bits()), *shift_amount);
        }
    } else if (const_int_divisor &&
               t.is_int() &&
               (t.bits() == 8 || t.bits() == 16 || t.bits() == 32) &&
               *const_int_divisor > 1 &&
               ((t.bits() > 8 && *const_int_divisor < 256) || *const_int_divisor < 128)) {

        int64_t multiplier;
        int shift;
        if (t.bits() == 32) {
            if (round_to_zero) {
                multiplier = IntegerDivision::table_srz32[*const_int_divisor][2];
                shift = IntegerDivision::table_srz32[*const_int_divisor][3];
            } else {
                multiplier = IntegerDivision::table_s32[*const_int_divisor][2];
                shift = IntegerDivision::table_s32[*const_int_divisor][3];
            }
        } else if (t.bits() == 16) {
            if (round_to_zero) {
                multiplier = IntegerDivision::table_srz16[*const_int_divisor][2];
                shift = IntegerDivision::table_srz16[*const_int_divisor][3];
            } else {
                multiplier = IntegerDivision::table_s16[*const_int_divisor][2];
                shift = IntegerDivision::table_s16[*const_int_divisor][3];
            }
        } else {
            // 8 bit
            if (round_to_zero) {
                multiplier = IntegerDivision::table_srz8[*const_int_divisor][2];
                shift = IntegerDivision::table_srz8[*const_int_divisor][3];
            } else {
                multiplier = IntegerDivision::table_s8[*const_int_divisor][2];
                shift = IntegerDivision::table_s8[*const_int_divisor][3];
            }
        }
        Expr num = a;

        // Make an all-ones mask if the numerator is negative
        Type num_as_uint_t = num.type().with_code(Type::UInt);
        Expr sign = cast(num_as_uint_t, num >> make_const(UInt(t.bits()), t.bits() - 1));

        // If the numerator is negative, we want to either flip the bits (when
        // rounding to negative infinity), or negate the numerator (when
        // rounding to zero).
        if (round_to_zero) {
            num = abs(num);
        } else {
            // Flip the numerator bits if the mask is high.
            num = cast(num_as_uint_t, num);
            num = num ^ sign;
        }

        // Multiply and keep the high half of the
        // result, and then apply the shift.
        internal_assert(num.type().can_represent(multiplier));
        Expr mult = make_const(num.type(), multiplier);
        num = mul_shift_right(num, mult, shift + num.type().bits());

        // Maybe flip the bits back or negate again.
        num = cast(a.type(), num ^ sign);
        if (round_to_zero) {
            num -= sign;
        }

        return num;
    } else if (const_uint_divisor &&
               t.is_uint() &&
               (t.bits() == 8 || t.bits() == 16 || t.bits() == 32) &&
               *const_uint_divisor > 1 && *const_uint_divisor < 256) {

        int64_t method, multiplier, shift;
        if (t.bits() == 32) {
            method = IntegerDivision::table_u32[*const_uint_divisor][1];
            multiplier = IntegerDivision::table_u32[*const_uint_divisor][2];
            shift = IntegerDivision::table_u32[*const_uint_divisor][3];
        } else if (t.bits() == 16) {
            method = IntegerDivision::table_u16[*const_uint_divisor][1];
            multiplier = IntegerDivision::table_u16[*const_uint_divisor][2];
            shift = IntegerDivision::table_u16[*const_uint_divisor][3];
        } else {
            method = IntegerDivision::table_u8[*const_uint_divisor][1];
            multiplier = IntegerDivision::table_u8[*const_uint_divisor][2];
            shift = IntegerDivision::table_u8[*const_uint_divisor][3];
        }

        internal_assert(method != 0)
            << "method 0 division is for powers of two and should have been handled elsewhere\n";
        const Expr &num = a;

        // Widen, multiply, narrow
        Expr mult = make_const(num.type(), multiplier);
        Expr val = mul_shift_right(num, mult, (method == 1 ? shift : 0) + num.type().bits());

        if (method == 2) {
            // Average with original numerator.
            val = Call::make(val.type(), Call::sorted_avg, {val, num}, Call::PureIntrinsic);
        } else if (method == 3) {
            // Average with original numerator, rounding up. This
            // method exists because this is cheaper than averaging
            // with the original numerator on x86, where there's an
            // average-round-up instruction (pavg), but no
            // average-round-down instruction. Using method 2,
            // sorted_avg lowers to three instructions on x86.
            //
            // On ARM and other architectures with both
            // average-round-up and average-round-down instructions
            // there's no reason to prefer either method 2 or method 3
            // over the other.
            val = rounding_halving_add(val, num);
        }

        // Do the final shift
        if (shift && (method == 2 || method == 3)) {
            val = val >> make_const(UInt(t.bits()), shift);
        }

        return val;
    } else if (round_to_zero) {
        // Return the input division unchanged.
        return Call::make(a.type(), Call::div_round_to_zero, {a, b}, Call::PureIntrinsic);
    } else {
        return lower_euclidean_div(a, b);
    }
}

Expr lower_int_uint_mod(const Expr &a, const Expr &b) {
    // Detect if it's a small int modulus
    auto const_int_divisor = as_const_int(b);
    auto const_uint_divisor = as_const_uint(b);

    Type t = a.type();
    internal_assert(!t.is_float())
        << "lower_int_uint_div is not meant to handle floating-point case.\n";

    if (is_const_power_of_two_integer(b)) {
        return a & simplify(b - 1);
    } else if (const_int_divisor &&
               t.is_int() &&
               (t.bits() == 8 || t.bits() == 16 || t.bits() == 32) &&
               *const_int_divisor > 1 &&
               ((t.bits() > 8 && *const_int_divisor < 256) || *const_int_divisor < 128)) {
        // We can use our fast signed integer division
        return common_subexpression_elimination(a - (a / b) * b);
    } else if (const_uint_divisor &&
               t.is_uint() &&
               (t.bits() == 8 || t.bits() == 16 || t.bits() == 32) &&
               *const_uint_divisor > 1 && *const_uint_divisor < 256) {
        // We can use our fast unsigned integer division
        return common_subexpression_elimination(a - (a / b) * b);
    } else {
        // To match our definition of division, mod should be between 0
        // and |b|.
        return lower_euclidean_mod(a, b);
    }
}

namespace {
std::pair<Expr, Expr> unsigned_long_div_mod_round_to_zero(Expr &num, const Expr &den,
                                                          std::optional<uint64_t> upper_bound) {
    internal_assert(num.type() == den.type());
    internal_assert(num.type().is_uint());
    Type ty = num.type();
    Expr q = make_zero(ty);
    Expr leading_zeros = cast(ty, count_leading_zeros(den));
    // Each iteration of the loop below checks for a bit in the result.
    const int times = ty.bits();
    int start = 1;
    if (upper_bound) {
        // Set start to times - (index of most significant bit in max_val)
        // as for each iteration:
        //     (1 << shift) <= upper_bound
        start = times;
        uint64_t max_val = *upper_bound;
        while (max_val >>= 1) {
            --start;
        }
        debug(1) << "Max value for long division: " << *upper_bound
                 << ". Evaluate only first " << 1 + times - start << " bits.\n";
    }
    Expr r = num;
    for (int i = start; i <= times; i++) {
        // Check if the bit at 'shift' index should be set in the result.
        int shift = times - i;
        Expr shift_expr = make_const(ty, shift);
        Expr new_r = r - (den << shift_expr);
        // Don't drop any set bits from den after shift. The bit is set if
        // den << shift is no more than remainder.
        Expr bit_set = ((shift_expr <= leading_zeros) && r >= (den << shift_expr));
        // Update the  and the quotient.
        r = select(bit_set, new_r, r);
        q = select(bit_set, make_const(ty, uint64_t(1) << shift) | q, q);
    }
    return {q, r};
}
}  // namespace

std::pair<Expr, Expr> long_div_mod_round_to_zero(const Expr &num, const Expr &den,
                                                 std::optional<uint64_t> max_abs) {
    debug(1) << "Using long div: (num: " << num << "); (den: " << den << ")\n";
    internal_assert(num.type() == den.type());
    Expr abs_num = (num.type().is_int()) ? abs(num) : num;
    Expr abs_den = (den.type().is_int()) ? abs(den) : den;
    std::pair<Expr, Expr> qr = unsigned_long_div_mod_round_to_zero(abs_num, abs_den, max_abs);
    Expr q = qr.first;
    Expr r = qr.second;
    // Correct the signs for quotient and remainder for signed integer division.
    if (num.type().is_int()) {
        Expr num_neg = num >> make_const(UInt(num.type().bits()), (num.type().bits() - 1));
        Expr den_neg = den >> make_const(UInt(num.type().bits()), (num.type().bits() - 1));
        q = cast(num.type(), q) * ((num_neg ^ den_neg) | 1);
        r = cast(num.type(), r) * (num_neg | 1);
    }
    q = simplify(common_subexpression_elimination(q));
    r = simplify(common_subexpression_elimination(r));
    return {q, r};
}

Expr lower_euclidean_div(Expr a, Expr b) {
    internal_assert(a.type() == b.type());

    Expr q;

    if (a.type().is_uint()) {
        // IROperator's div_round_to_zero will replace this with a / b for
        // unsigned ops, so create the intrinsic directly.
        Expr b_is_const_zero = (b == 0);
        if (!can_prove(!b_is_const_zero)) {
            b = b | cast(a.type(), b_is_const_zero);
        }
        q = Call::make(a.type(), Call::div_round_to_zero, {a, b}, Call::PureIntrinsic);
        q = select(b_is_const_zero, 0, q);
    } else {
        internal_assert(a.type().is_int());

        // Signed integer division sucks. It should be defined such
        // that it satisfies (a/b)*b + a%b = a, where 0 <= a%b < |b|,
        // i.e. Euclidean division.
        //
        // We additionally define division by zero to be zero, and
        // division of the most negative integer by -1 to be the most
        // negative integer.

        // See div_imp in IROperator.h for the C code we're trying to match.

        Expr zero = make_zero(a.type());
        Expr minus_one = make_const(a.type(), -1);

        Expr a_neg = a >> make_const(UInt(a.type().bits()), (a.type().bits() - 1));
        Expr b_neg = b >> make_const(UInt(b.type().bits()), (b.type().bits() - 1));
        Expr b_zero = select(b == zero, minus_one, zero);

        // Give the simplifier the chance to skip some of this nonsense
        if (can_prove(b != zero)) {
            b_zero = zero;
        }
        if (can_prove(a >= zero)) {
            a_neg = zero;
        } else if (can_prove(a < zero)) {
            a_neg = minus_one;
        }
        if (can_prove(b >= zero)) {
            b_neg = zero;
        } else if (can_prove(b < zero)) {
            b_neg = minus_one;
        }

        // If b is zero, set it to one instead to avoid faulting
        b -= b_zero;
        // If a is negative, add one to it to get the rounding to work out.
        a -= a_neg;
        // Do the C-style division
        q = Call::make(a.type(), Call::div_round_to_zero, {a, b}, Call::PureIntrinsic);
        // If a is negative, either add or subtract one, depending on
        // the sign of b, to fix the rounding. This can't overflow,
        // because we move the result towards zero in either case (we
        // add zero or one when q is negative, and subtract zero or
        // one when it's positive).
        q += a_neg & (~b_neg - b_neg);
        // Set the result to zero when b is zero
        q = q & ~b_zero;
    }

    q = simplify(common_subexpression_elimination(q));

    return q;
}

Expr lower_euclidean_mod(Expr a, Expr b) {
    Expr q;

    if (a.type().is_uint()) {
        Expr b_is_const_zero = (b == 0);
        if (!can_prove(!b_is_const_zero)) {
            b = b | cast(a.type(), b_is_const_zero);
        }
        q = Call::make(a.type(), Call::mod_round_to_zero, {a, b}, Call::PureIntrinsic);
        q = select(b_is_const_zero, make_zero(a.type()), q);
    } else {
        internal_assert(a.type().is_int());

        Expr zero = make_zero(a.type());
        Expr minus_one = make_const(a.type(), -1);

        Expr a_neg = a >> make_const(UInt(a.type().bits()), (a.type().bits() - 1));
        Expr b_neg = b >> make_const(UInt(a.type().bits()), (a.type().bits() - 1));
        Expr b_zero = select(b == zero, minus_one, zero);

        // Give the simplifier the chance to skip some of this nonsense
        if (can_prove(b != zero)) {
            b_zero = zero;
        }
        if (can_prove(a >= zero)) {
            a_neg = zero;
        } else if (can_prove(a < zero)) {
            a_neg = minus_one;
        }
        if (can_prove(b >= zero)) {
            b_neg = zero;
        } else if (can_prove(b < zero)) {
            b_neg = minus_one;
        }

        // If a is negative, add one to get the rounding to work out
        a -= a_neg;
        // Do the mod, avoiding taking mod by zero
        q = Call::make(a.type(), Call::mod_round_to_zero, {a, (b | b_zero)}, Call::PureIntrinsic);
        // If a is negative, we either need to add b - 1 to the
        // result, or -b - 1, depending on the sign of b.
        q += (a_neg & ((b ^ b_neg) + ~b_neg));
        // If b is zero, return zero by masking off the current result.
        q = q & ~b_zero;
    }

    q = simplify(common_subexpression_elimination(q));

    return q;
}

Expr lower_signed_shift_left(const Expr &a, const Expr &b) {
    internal_assert(b.type().is_int());
    if (auto const_int_b = as_const_int(b)) {
        Expr val;
        const uint64_t b_unsigned = std::abs(*const_int_b);
        if (*const_int_b >= 0) {
            val = a << make_const(UInt(a.type().bits()), b_unsigned);
        } else if (*const_int_b < 0) {
            val = a >> make_const(UInt(a.type().bits()), b_unsigned);
        }
        return common_subexpression_elimination(val);
    } else {
        // The abs() below uses Halide's abs operator. This eliminates the overflow
        // case for the most negative value because its result is unsigned.
        Expr b_unsigned = abs(b);
        Expr val = select(b >= 0, a << b_unsigned, a >> b_unsigned);
        return common_subexpression_elimination(val);
    }
}

Expr lower_signed_shift_right(const Expr &a, const Expr &b) {
    internal_assert(b.type().is_int());
    if (auto const_int_b = as_const_int(b)) {
        Expr val;
        const uint64_t b_unsigned = std::abs(*const_int_b);
        if (*const_int_b >= 0) {
            val = a >> make_const(UInt(a.type().bits()), b_unsigned);
        } else if (*const_int_b < 0) {
            val = a << make_const(UInt(a.type().bits()), b_unsigned);
        }
        return common_subexpression_elimination(val);
    } else {
        // The abs() below uses Halide's abs operator. This eliminates the overflow
        // case for the most negative value because its result is unsigned.
        Expr b_unsigned = abs(b);
        Expr val = select(b >= 0, a >> b_unsigned, a << b_unsigned);
        return common_subexpression_elimination(val);
    }
}

Expr lower_mux(const Call *mux) {
    internal_assert(mux->args.size() >= 2);
    Expr equiv = mux->args.back();
    Expr index = mux->args[0];
    if (const Broadcast *b = index.as<Broadcast>()) {
        index = b->value;
    }
    int num_vals = (int)mux->args.size() - 1;
    for (int i = num_vals - 1; i >= 0; i--) {
        equiv = select(index == make_const(index.type(), i), mux->args[i + 1], equiv);
    }
    return equiv;
}

// An implementation of rounding to nearest integer with ties to even to use for
// Halide::round. Written to avoid all use of c standard library functions so
// that it's cleanly vectorizable and a safe fallback on all platforms.
Expr lower_round_to_nearest_ties_to_even(const Expr &x) {
    Type bits_type = x.type().with_code(halide_type_uint);
    Type int_type = x.type().with_code(halide_type_int);

    // Make one half with the same sign as x
    Expr sign_bit = reinterpret(bits_type, x) & (cast(bits_type, 1) << (x.type().bits() - 1));
    Expr one_half = reinterpret(bits_type, cast(x.type(), 0.5f)) | sign_bit;
    Expr just_under_one_half = reinterpret(x.type(), one_half - 1);
    one_half = reinterpret(x.type(), one_half);
    // Do the same for the constant one.
    Expr one = reinterpret(bits_type, cast(x.type(), 1)) | sign_bit;
    // Round to nearest, with ties going towards zero
    Expr ix = cast(int_type, x + just_under_one_half);
    Expr a = cast(x.type(), ix);
    // Get the residual
    Expr diff = a - x;
    // Make a mask of all ones if the result is odd
    Expr odd = -cast(bits_type, ix & 1);
    // Make a mask of all ones if the result was a tie
    Expr tie = select(diff == one_half, cast(bits_type, -1), cast(bits_type, 0));
    // If it was a tie, and the result is odd, we should have rounded in the
    // other direction.
    Expr correction = reinterpret(x.type(), odd & tie & one);
    return common_subexpression_elimination(a - correction);
}

Expr lower_round_half_away_from_zero(const Expr &x) {
    // Adding the largest float below one half, with x's sign, then truncating
    // rounds ties away from zero. Adding one half instead would round, e.g.,
    // that largest float itself up to one.
    Type bits_type = x.type().with_code(halide_type_uint);
    Expr sign_bit = reinterpret(bits_type, x) & (cast(bits_type, 1) << (x.type().bits() - 1));
    Expr just_under_one_half = reinterpret(x.type(), (reinterpret(bits_type, cast(x.type(), 0.5f)) - 1) | sign_bit);
    return common_subexpression_elimination(trunc(x + just_under_one_half));
}

namespace {
std::optional<int64_t> get_md_int(llvm::Metadata *value) {
    if (!value) {
        return std::nullopt;
    }
    llvm::ConstantAsMetadata *cam = llvm::cast<llvm::ConstantAsMetadata>(value);
    if (!cam) {
        return std::nullopt;
    }
    llvm::ConstantInt *c = llvm::cast<llvm::ConstantInt>(cam->getValue());
    if (!c) {
        return std::nullopt;
    }
    return c->getSExtValue();
}

std::optional<bool> get_md_bool(llvm::Metadata *value) {
    if (auto r = get_md_int(value)) {
        return *r != 0;
    } else {
        return std::nullopt;
    }
}

std::optional<std::string> get_md_string(llvm::Metadata *value) {
    if (!value) {
        return std::nullopt;
    }
    llvm::MDString *c = llvm::dyn_cast<llvm::MDString>(value);
    if (c) {
        return c->getString().str();
    }
    return std::nullopt;
}

bool get_modflag_bool(const llvm::Module &mod, const char *flag, bool or_default = false) {
    return get_md_bool(mod.getModuleFlag(flag)).value_or(or_default);
}

int get_modflag_int(const llvm::Module &mod, const char *flag, int or_default = 0) {
    return get_md_int(mod.getModuleFlag(flag)).value_or(or_default);
}

std::string get_modflag_string(const llvm::Module &mod, const char *flag, const std::string &or_default = {}) {
    return get_md_string(mod.getModuleFlag(flag)).value_or(or_default);
}

#if defined(WITH_AARCH64) && LLVM_VERSION >= 240
const llvm::cl::LibraryOptionsContext *get_arm64e_x1_library_options() {
    static llvm::cl::LibraryOptionsContext ctx;
    static std::once_flag init_once;
    std::call_once(init_once, []() {
        CodeGen_LLVM::initialize_llvm();
        const llvm::cl::LibraryOptionsContext &base = get_llvm_library_options();
        // In LLVM 24+, target backend flags migrated from cl::opt to per-context
        // TableGen LibraryOptions read from TargetOptions::MCOptions::LibraryOptions.
        // Enable aarch64-use-featcpa-codegen first, then replay any LibraryOptions
        // parsed from HL_LLVM_ARGS so explicit user overrides still win and other
        // HL_LLVM_ARGS flags remain active. Pass &llvm::nulls() so this stays
        // non-fatal if a future LLVM release enables CPA codegen unconditionally
        // and removes the flag.
        std::vector<const char *> default_args = {"llc", "-aarch64-use-featcpa-codegen=true"};
        llvm::cl::parseCommandLineOptions(ctx, default_args, "Halide compiler\n", &llvm::nulls());
        if (!base.args().empty()) {
            std::vector<const char *> replay_args;
            replay_args.reserve(base.args().size() + 1);
            replay_args.push_back("llc");
            replay_args.insert(replay_args.end(), base.args().begin(), base.args().end());
            llvm::cl::parseCommandLineOptions(ctx, replay_args, "Halide compiler\n", &llvm::nulls());
        }
    });
    return &ctx;
}
#endif

}  // namespace

#if LLVM_VERSION >= 240
llvm::cl::LibraryOptionsContext &get_llvm_library_options() {
    static llvm::cl::LibraryOptionsContext ctx;
    return ctx;
}
#endif

void get_target_options(const llvm::Module &module, llvm::TargetOptions &options) {
    std::string mabi = get_modflag_string(module, "halide_mabi");

    options = llvm::TargetOptions();
#if LLVM_VERSION < 240
    bool use_soft_float_abi = get_modflag_bool(module, "halide_use_soft_float_abi");
    bool per_instruction_fast_math_flags = get_modflag_bool(module, "halide_per_instruction_fast_math_flags");

    options.AllowFPOpFusion = per_instruction_fast_math_flags ? llvm::FPOpFusion::Strict : llvm::FPOpFusion::Fast;
#if LLVM_VERSION < 230
    options.NoInfsFPMath = !per_instruction_fast_math_flags;
    options.NoNaNsFPMath = !per_instruction_fast_math_flags;
#endif
    options.HonorSignDependentRoundingFPMathOption = !per_instruction_fast_math_flags;
    options.FloatABIType = use_soft_float_abi ? llvm::FloatABI::Soft : llvm::FloatABI::Hard;
#endif
    options.NoZerosInBSS = false;
    options.GuaranteedTailCallOpt = false;
    options.FunctionSections = true;
    options.UseInitArray = true;
    options.MCOptions.X86RelaxRelocations = false;
    options.MCOptions.ABIName = mabi;
#if LLVM_VERSION >= 240
    CodeGen_LLVM::initialize_llvm();
    options.MCOptions.LibraryOptions = &get_llvm_library_options();
#ifdef WITH_AARCH64
    if (get_modflag_bool(module, "halide_arm64e_x1")) {
        options.MCOptions.LibraryOptions = get_arm64e_x1_library_options();
    }
#endif
#endif
}

void clone_target_options(const llvm::Module &from, llvm::Module &to) {
    to.setTargetTriple(from.getTargetTriple());

    llvm::LLVMContext &context = to.getContext();

    // Clone bool metadata
    for (const char *s : {"halide_use_soft_float_abi",
                          "halide_use_pic",
                          "halide_enable_backtraces",
                          "halide_arm64e_x1"}) {
        if (auto md = get_md_bool(from.getModuleFlag(s))) {
            to.addModuleFlag(llvm::Module::Warning, s, *md ? 1 : 0);
        }
    }

    // Clone string metadata
    if (auto md = get_md_string(from.getModuleFlag("float-abi"))) {
        to.addModuleFlag(llvm::Module::Error, "float-abi", llvm::MDString::get(context, *md));
    }
    for (const char *s : {"halide_mcpu_target",
                          "halide_mcpu_tune",
                          "halide_mattrs"}) {

        if (auto md = get_md_string(from.getModuleFlag(s))) {
            to.addModuleFlag(llvm::Module::Warning, s, llvm::MDString::get(context, *md));
        }
    }
}

std::unique_ptr<llvm::TargetMachine> make_target_machine(const llvm::Module &module) {
    std::string error_string;

    const llvm::Target *llvm_target = llvm::TargetRegistry::lookupTarget(module.getTargetTriple(), error_string);
    if (!llvm_target) {
        std::cout << error_string << "\n";
        llvm::TargetRegistry::printRegisteredTargetsForVersion(llvm::outs());
    }
    auto triple = llvm::Triple(module.getTargetTriple());
    internal_assert(llvm_target) << "Could not create LLVM target for " << triple.str() << "\n";

    llvm::TargetOptions options;
    get_target_options(module, options);

    bool use_pic = get_modflag_bool(module, "halide_use_pic", true);
    bool use_large_code_model = get_modflag_bool(module, "halide_use_large_code_model");

    // Get module mcpu_target and mattrs.
    std::string mcpu_target = get_modflag_string(module, "halide_mcpu_target");
    std::string mattrs = get_modflag_string(module, "halide_mattrs");

    auto *tm = llvm_target->createTargetMachine(
        triple,
        mcpu_target,
        mattrs,
        options,
        use_pic ? llvm::Reloc::PIC_ : llvm::Reloc::Static,
        use_large_code_model ? llvm::CodeModel::Large : llvm::CodeModel::Small,
        CodeGenOptLevel::Aggressive);
    return std::unique_ptr<llvm::TargetMachine>(tm);
}

void set_function_attributes_from_halide_target_options(llvm::Function &fn) {
    llvm::Module &module = *fn.getParent();

    std::string mcpu_target = get_modflag_string(module, "halide_mcpu_target");
    std::string mcpu_tune = get_modflag_string(module, "halide_mcpu_tune");
    std::string mattrs = get_modflag_string(module, "halide_mattrs");
    int64_t vscale_range = get_modflag_int(module, "halide_effective_vscale");
    bool enable_bt = get_modflag_int(module, "halide_enable_backtraces");

    fn.addFnAttr("target-cpu", mcpu_target);
    fn.addFnAttr("tune-cpu", mcpu_tune);
    fn.addFnAttr("target-features", mattrs);
    if (enable_bt) {
        fn.addFnAttr("frame-pointer", "all");
        fn.setUWTableKind(llvm::UWTableKind::Default);
    }

    // Halide-generated IR is not exception-safe.
    // No exception should unwind out of Halide functions.
    // No exception should be thrown within Halide functions.
    // All functions called by the Halide function must not unwind.
    fn.setDoesNotThrow();

    // Side-effect-free loops are undefined.
    // But asserts and external calls *might* abort.
    fn.setMustProgress();

    // Turn off approximate reciprocals for division. It's too
    // inaccurate even for us.
    fn.addFnAttr("reciprocal-estimates", "none");

    // If a fixed vscale is asserted, add it as an attribute on the function
    // except for those which already have vscale_range for some purpose
    if (vscale_range != 0 && !fn.hasFnAttribute(llvm::Attribute::VScaleRange)) {
        fn.addFnAttr(llvm::Attribute::getWithVScaleRangeArgs(
            module.getContext(), vscale_range, vscale_range));
    }

    if (!fn.isIntrinsic() && module.getTargetTriple().isArm64e()) {
        fn.addFnAttr("ptrauth-returns");
        fn.addFnAttr("ptrauth-calls");
        fn.addFnAttr("ptrauth-auth-traps");
        fn.addFnAttr("ptrauth-indirect-gotos");
        fn.addFnAttr("aarch64-jump-table-hardening");
        if (get_modflag_bool(module, "halide_arm64e_x1")) {
            fn.addFnAttr("branch-protection-pauth-lr");
        }
    }
}

void apply_arm64e_pointer_authentication(llvm::Module &module, const Target &target) {
    if (!target.has_feature(Target::ARM64e) && !target.has_feature(Target::ARM64eX1)) {
        return;
    }

    llvm::LLVMContext &ctx = module.getContext();
    llvm::ConstantInt *ptrauth_key = llvm::ConstantInt::get(llvm::Type::getInt32Ty(ctx), 0);
    llvm::ConstantInt *ptrauth_disc = llvm::ConstantInt::get(llvm::Type::getInt64Ty(ctx), 0);
    llvm::Constant *null_ptr = llvm::Constant::getNullValue(llvm::PointerType::get(ctx, 0));

    auto is_in_llvm_intrinsic_global = [](const llvm::User *u, auto &self) -> bool {
        if (const auto *gv = llvm::dyn_cast<llvm::GlobalVariable>(u)) {
            return gv->getName() == "llvm.used" ||
                   gv->getName() == "llvm.compiler.used" ||
                   gv->getName() == "llvm.global_ctors" ||
                   gv->getName() == "llvm.global_dtors";
        }
        if (llvm::isa<llvm::Constant>(u) && !llvm::isa<llvm::GlobalValue>(u)) {
            for (const llvm::User *parent : u->users()) {
                if (self(parent, self)) {
                    return true;
                }
            }
        }
        return false;
    };

    auto should_sign_use = [&](llvm::Use &u) -> bool {
        llvm::User *user = u.getUser();
        if (auto *cb = llvm::dyn_cast<llvm::CallBase>(user)) {
            if (cb->isCallee(&u)) {
                return false;
            }
        }
        if (llvm::isa<llvm::ConstantPtrAuth>(user) ||
            llvm::isa<llvm::GlobalAlias>(user) ||
            llvm::isa<llvm::Function>(user) ||
            llvm::isa<llvm::BlockAddress>(user)) {
            return false;
        }
        if (is_in_llvm_intrinsic_global(user, is_in_llvm_intrinsic_global)) {
            return false;
        }
        return true;
    };

    for (llvm::Function &fn : module) {
        if (fn.isIntrinsic()) {
            continue;
        }
        bool has_signable_use = false;
        for (llvm::Use &u : fn.uses()) {
            if (should_sign_use(u)) {
                has_signable_use = true;
                break;
            }
        }
        if (has_signable_use) {
            llvm::Constant *signed_fn = llvm::ConstantPtrAuth::get(
                &fn, ptrauth_key, ptrauth_disc, null_ptr, null_ptr);
            fn.replaceUsesWithIf(signed_fn, should_sign_use);
        }
    }

    auto clear_opportunistic_tail_call = [&](llvm::CallBase *call) {
        // LLVM's AArch64 AUTH_TCRETURN lowering does not yet support
        // branch-protection-pauth-lr; clear opportunistic tail markers.
        if (target.has_feature(Target::ARM64eX1)) {
            if (auto *ci = llvm::dyn_cast<llvm::CallInst>(call)) {
                if (ci->isTailCall() && !ci->isMustTailCall()) {
                    ci->setTailCall(false);
                }
            }
        }
    };

    llvm::OperandBundleDef ptrauth_bundle(
        "ptrauth", std::vector<llvm::Value *>{ptrauth_key, ptrauth_disc});
    for (llvm::Function &fn : module) {
        for (llvm::BasicBlock &bb : fn) {
            for (llvm::Instruction &inst : llvm::make_early_inc_range(bb)) {
                auto *cb = llvm::dyn_cast<llvm::CallBase>(&inst);
                if (!cb || cb->isInlineAsm() ||
                    cb->getCalledFunction() != nullptr ||
                    llvm::isa<llvm::Constant>(cb->getCalledOperand())) {
                    continue;
                }
                if (cb->getOperandBundle(llvm::LLVMContext::OB_ptrauth).has_value()) {
                    clear_opportunistic_tail_call(cb);
                    continue;
                }
                llvm::CallBase *signed_cb =
                    llvm::CallBase::Create(cb, ptrauth_bundle, cb->getIterator());
                clear_opportunistic_tail_call(signed_cb);
                cb->replaceAllUsesWith(signed_cb);
                cb->eraseFromParent();
            }
        }
    }

    internal_assert(!verifyModule(module, &llvm::errs()));
}

void workaround_aarch64_sve_bitcast_i1_extract(llvm::Module &module, const Target &target) {
    // Workaround for https://github.com/llvm/llvm-project/issues/257039:
    // On AArch64 SVE/SVE2/SME, InstCombine canonicalizes
    //   trunc (extractelement <vscale x N x iM> %v, C) to i1
    // into
    //   extractelement (bitcast <vscale x N x iM> %v to <vscale x (N*M) x i1>), C*M.
    // SelectionDAG then silently miscompiles i8/i16 (spilling and loading a
    // full byte with ldrb without masking bit 0) and asserts on i32/i64
    // ("Splitting vector, but not in half!").
    if (target.arch != Target::ARM || target.bits != 64 ||
        !(target.has_feature(Target::SVE) || target.has_feature(Target::SVE2) ||
          target.has_feature(Target::SME2))) {
        return;
    }
    // Escape hatch for the expect-fail sentinel test
    // (correctness_sve2_bool_extract_llvm_bug_sentinel) that alerts us once
    // upstream LLVM fixes #257039 so this workaround can be removed.
    if (!get_env_variable("HL_DISABLE_LLVM_SVE_I1_WORKAROUND").empty()) {
        return;
    }

    LLVMContext &ctx = module.getContext();
    const bool is_little_endian = module.getDataLayout().isLittleEndian();
    llvm::Type *i1_ty = llvm::Type::getInt1Ty(ctx);

    std::set<llvm::BitCastInst *> maybe_dead_bitcasts;
    bool modified = false;

    for (llvm::Function &fn : module) {
        if (fn.isDeclaration()) {
            continue;
        }
        for (llvm::BasicBlock &bb : fn) {
            for (llvm::Instruction &inst : llvm::make_early_inc_range(bb)) {
                auto *ee = llvm::dyn_cast<llvm::ExtractElementInst>(&inst);
                if (!ee) {
                    continue;
                }
                auto *dst_vty = llvm::dyn_cast<llvm::ScalableVectorType>(ee->getVectorOperandType());
                if (!dst_vty || !dst_vty->getElementType()->isIntegerTy(1)) {
                    continue;
                }
                auto *bc = llvm::dyn_cast<llvm::BitCastInst>(ee->getVectorOperand());
                if (!bc) {
                    continue;
                }
                auto *src_vty = llvm::dyn_cast<llvm::ScalableVectorType>(bc->getSrcTy());
                if (!src_vty) {
                    continue;
                }
                llvm::Type *src_elem_ty = src_vty->getElementType();
                if (src_elem_ty->isIntegerTy(1) || !src_elem_ty->isSized()) {
                    continue;
                }
                const uint64_t elem_bits = src_elem_ty->getPrimitiveSizeInBits().getFixedValue();
                if (elem_bits <= 1 || (elem_bits & (elem_bits - 1)) != 0) {
                    continue;
                }

                llvm::IRBuilder<> builder(ee);
                llvm::Value *src_vec = bc->getOperand(0);
                llvm::Type *elem_int_ty = llvm::Type::getIntNTy(ctx, static_cast<unsigned>(elem_bits));
                if (!src_elem_ty->isIntegerTy()) {
                    auto *int_vty = llvm::ScalableVectorType::get(
                        elem_int_ty, src_vty->getMinNumElements());
                    src_vec = builder.CreateBitCast(src_vec, int_vty);
                }

                llvm::Value *bit_idx = ee->getIndexOperand();
                llvm::Type *idx_ty = bit_idx->getType();
                llvm::Value *shifted = nullptr;
                if (auto *ci = llvm::dyn_cast<llvm::ConstantInt>(bit_idx)) {
                    const uint64_t raw_idx = ci->getZExtValue();
                    const uint64_t lane = raw_idx / elem_bits;
                    uint64_t bit_off = raw_idx % elem_bits;
                    if (!is_little_endian) {
                        bit_off = (elem_bits - 1) - bit_off;
                    }
                    llvm::Value *elem = builder.CreateExtractElement(
                        src_vec, llvm::ConstantInt::get(idx_ty, lane));
                    shifted = (bit_off == 0) ?
                                  elem :
                                  builder.CreateLShr(elem, llvm::ConstantInt::get(elem_int_ty, bit_off));
                } else {
                    unsigned shift_amt = 0;
                    for (uint64_t b = elem_bits; b > 1; b >>= 1) {
                        shift_amt++;
                    }
                    llvm::Value *lane = builder.CreateLShr(
                        bit_idx, llvm::ConstantInt::get(idx_ty, shift_amt));
                    llvm::Value *bit_off = builder.CreateAnd(
                        bit_idx, llvm::ConstantInt::get(idx_ty, elem_bits - 1));
                    bit_off = builder.CreateZExtOrTrunc(bit_off, elem_int_ty);
                    if (!is_little_endian) {
                        bit_off = builder.CreateSub(
                            llvm::ConstantInt::get(elem_int_ty, elem_bits - 1), bit_off);
                    }
                    llvm::Value *elem = builder.CreateExtractElement(src_vec, lane);
                    shifted = builder.CreateLShr(elem, bit_off);
                }

                llvm::Value *res = builder.CreateTrunc(shifted, i1_ty);
                ee->replaceAllUsesWith(res);
                ee->eraseFromParent();
                maybe_dead_bitcasts.insert(bc);
                modified = true;
            }
        }
    }

    for (llvm::BitCastInst *bc : maybe_dead_bitcasts) {
        if (bc->use_empty()) {
            bc->eraseFromParent();
        }
    }

    if (modified) {
        internal_assert(!verifyModule(module, &llvm::errs()));
    }
}

void embed_bitcode(llvm::Module *M, const string &halide_command) {
    // Save llvm.compiler.used and remove it.
    SmallVector<Constant *, 2> used_array;
    SmallVector<GlobalValue *, 4> used_globals;
    llvm::Type *used_element_type = PointerType::get(M->getContext(), 0);
    GlobalVariable *used = collectUsedGlobalVariables(*M, used_globals, true);
    for (auto *GV : used_globals) {
        if (GV->getName() != "llvm.embedded.module" &&
            GV->getName() != "llvm.cmdline") {
            used_array.push_back(
                ConstantExpr::getPointerBitCastOrAddrSpaceCast(GV, used_element_type));
        }
    }
    if (used) {
        used->eraseFromParent();
    }

    // Embed the bitcode for the llvm module.
    std::string data;
    Triple triple(M->getTargetTriple());
    // Create a constant that contains the bitcode.
    llvm::raw_string_ostream OS(data);
    llvm::WriteBitcodeToFile(*M, OS, /* ShouldPreserveUseListOrder */ true);
    ArrayRef<uint8_t> module_data =
        ArrayRef<uint8_t>((const uint8_t *)OS.str().data(), OS.str().size());

    llvm::Constant *module_constant =
        llvm::ConstantDataArray::get(M->getContext(), module_data);
    llvm::GlobalVariable *GV = new llvm::GlobalVariable(
        *M, module_constant->getType(), true, llvm::GlobalValue::PrivateLinkage,
        module_constant);
    GV->setSection((triple.getObjectFormat() == Triple::MachO) ? "__LLVM,__bitcode" : ".llvmbc");
    used_array.push_back(
        ConstantExpr::getPointerBitCastOrAddrSpaceCast(GV, used_element_type));
    if (llvm::GlobalVariable *old =
            M->getGlobalVariable("llvm.embedded.module", true)) {
        internal_assert(old->hasOneUse()) << "llvm.embedded.module can only be used once in llvm.compiler.used";
        GV->takeName(old);
        old->eraseFromParent();
    } else {
        GV->setName("llvm.embedded.module");
    }

    // Embed command-line options.
    ArrayRef<uint8_t> command_line_data(const_cast<uint8_t *>(reinterpret_cast<const uint8_t *>(halide_command.data())),
                                        halide_command.size());
    llvm::Constant *command_line_constant =
        llvm::ConstantDataArray::get(M->getContext(), command_line_data);
    GV = new llvm::GlobalVariable(*M, command_line_constant->getType(), true,
                                  llvm::GlobalValue::PrivateLinkage,
                                  command_line_constant);

    GV->setSection((triple.getObjectFormat() == Triple::MachO) ? "__LLVM,__cmdline" : ".llvmcmd");
    used_array.push_back(
        ConstantExpr::getPointerBitCastOrAddrSpaceCast(GV, used_element_type));
    if (llvm::GlobalVariable *old =
            M->getGlobalVariable("llvm.cmdline", true)) {
        internal_assert(old->hasOneUse()) << "llvm.cmdline can only be used once in llvm.compiler.used";
        GV->takeName(old);
        old->eraseFromParent();
    } else {
        GV->setName("llvm.cmdline");
    }

    if (!used_array.empty()) {
        // Recreate llvm.compiler.used.
        ArrayType *ATy = ArrayType::get(used_element_type, used_array.size());
        auto *new_used = new GlobalVariable(
            *M, ATy, false, llvm::GlobalValue::AppendingLinkage,
            llvm::ConstantArray::get(ATy, used_array), "llvm.compiler.used");
        new_used->setSection("llvm.metadata");
    }
}

Expr lower_concat_bits(const Call *op) {
    internal_assert(op->is_intrinsic(Call::concat_bits));
    internal_assert(!op->args.empty());

    Expr result = make_zero(op->type);
    int shift = 0;
    for (const Expr &e : op->args) {
        result = result | (cast(result.type(), e) << shift);
        shift += e.type().bits();
    }
    return result;
}

Expr lower_extract_bits(const Call *op) {
    Expr e = op->args[0];
    // Do a shift-and-cast as a uint, which will zero-fill any out-of-range
    // bits for us.
    if (!e.type().is_uint()) {
        e = reinterpret(e.type().with_code(halide_type_uint), e);
    }
    e = e >> op->args[1];
    e = cast(op->type.with_code(halide_type_uint), e);
    if (op->type != e.type()) {
        e = reinterpret(op->type, e);
    }
    e = simplify(e);
    return e;
}

}  // namespace Internal
}  // namespace Halide
