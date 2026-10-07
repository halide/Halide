#include <map>
#include <set>
#include <sstream>

#include "CSE.h"
#include "CodeGen_CPU.h"
#include "CodeGen_Internal.h"
#include "ConciseCasts.h"
#include "ConstantBounds.h"
#include "Debug.h"
#include "DecomposeVectorShuffle.h"
#include "DistributeShifts.h"
#include "FindIntrinsics.h"
#include "IREquality.h"
#include "IRMatch.h"
#include "IRMutator.h"
#include "IROperator.h"
#include "IRPrinter.h"
#include "LLVM_Headers.h"
#include "OptimizeShuffles.h"
#include "Simplify.h"
#include "Substitute.h"
#include "Target.h"
#include "Util.h"

namespace Halide {
namespace Internal {

using std::ostringstream;
using std::pair;
using std::string;
using std::vector;

using namespace Halide::ConciseCasts;
using namespace llvm;

#if defined(WITH_ARM) || defined(WITH_AARCH64)

namespace {

// Rewrite ((x >> y) & m) << c, with a varying y, as (x << (c - y)) & (m << c),
// i.e. move the bit field at y straight to c. Neon's [us]shl shifts right for
// negative amounts, so this saves a shift. The mask may also be written as % 2^w.
// Returns an undefined Expr if the pattern doesn't apply.
Expr fuse_bit_field_shifts(const Call *op) {
    using namespace IRMatcher;

    const Type &t = op->type;
    if (!op->is_intrinsic(Call::shift_left) || !t.is_vector() || t.bits() < 8 || t.bits() > 64) {
        return Expr();
    }
    // Neon's [us]shl table covers 8/16/32/64-bit signed and unsigned vectors.
    // Assert that this type is covered so the signed shift below cannot fall
    // back to a generic LLVM shift.
    internal_assert(t.is_vector() && t.is_int_or_uint() &&
                    (t.bits() == 8 || t.bits() == 16 || t.bits() == 32 || t.bits() == 64))
        << "Unexpected type for Neon bit-field shift fusion: " << t << "\n";

    Wild<0> x;
    Wild<1> y;
    WildConst<0> m;
    WildConst<1> c;

    auto canonicalize = rewriter(op, t);
    // Halide's mod is Euclidean, so this also holds for signed inputs.
    Expr e = canonicalize((x % m) << c, (x & fold(m - 1)) << c,
                          m > 0 && (m & (m - 1)) == 0) ?
                 canonicalize.result :
                 Expr(op);

    auto rewrite = rewriter(e, t);
    auto as_signed = [&](auto &&e) { return cast(t.with_code(halide_type_int), e); };
    if (rewrite(((x >> y) & m) << c,
                (x << (as_signed(c) - as_signed(y))) & fold(m << c),
                c >= 0 && c < t.bits() && !is_const(y))) {
        ConstantInterval bounds = constant_integer_bounds(y.make(rewrite.state, t));
        if (bounds.is_bounded() && bounds.min >= 0 && bounds.max < t.bits()) {
            return rewrite.result;
        }
    }
    return Expr();
}

// Substitute in loads that feed into slicing shuffles, to help with vld2/3/4
// emission. These are commonly lifted as lets because they get used by multiple
// interleaved slices of the same load.
class SubstituteInStridedLoads : public IRMutator {
    Scope<Expr> loads;
    std::map<std::string, std::vector<std::string>> vars_per_buffer;
    std::set<std::string> poisoned_vars;

    template<typename LetOrLetStmt>
    auto visit_let(const LetOrLetStmt *op) -> decltype(op->body) {
        const Load *l = op->value.template as<Load>();
        const Ramp *r = l ? l->index.as<Ramp>() : nullptr;
        auto body = op->body;
        if (r && is_const_one(r->stride)) {
            ScopedBinding bind(loads, op->name, op->value);
            vars_per_buffer[l->name].push_back(op->name);
            body = mutate(op->body);
            vars_per_buffer[l->name].pop_back();
            poisoned_vars.erase(l->name);
        } else {
            body = mutate(op->body);
        }

        // Unconditionally preserve the let, because there may be unsubstituted uses of
        // it. It'll get dead-stripped by LLVM if not.
        return LetOrLetStmt::make(op->name, op->value, body);
    }

    Expr visit(const Let *op) override {
        return visit_let(op);
    }

    Stmt visit(const LetStmt *op) override {
        return visit_let(op);
    }

    // Avoid substituting a load over an intervening store
    Stmt visit(const Store *op) override {
        auto it = vars_per_buffer.find(op->name);
        if (it != vars_per_buffer.end()) {
            for (const auto &v : it->second) {
                poisoned_vars.insert(v);
            }
        }
        return IRMutator::visit(op);
    }

    Expr visit(const Shuffle *op) override {
        auto slice = op->is_slice();
        const Variable *var = op->vectors[0].as<Variable>();
        const Expr *vec = nullptr;
        if (slice &&
            var &&
            poisoned_vars.count(var->name) == 0 &&
            op->vectors.size() == 1 &&
            2 <= slice->stride && slice->stride <= 4 &&
            slice->begin < slice->stride &&
            (vec = loads.find(var->name))) {
            return Shuffle::make_slice({*vec}, slice->begin, slice->stride, op->type.lanes());
        } else {
            return IRMutator::visit(op);
        }
    }

    using IRMutator::visit;
};

/** A code generator that emits ARM code from a given Halide stmt. */
class CodeGen_ARM : public CodeGen_CPU {
public:
    /** Create an ARM code generator for the given arm target. */
    CodeGen_ARM(const Target &);

protected:
    using CodeGen_CPU::visit;

    /** Similar to llvm_type_of, but allows providing a VectorTypeConstraint to
     * force Fixed or VScale vector results. */
    llvm::Type *llvm_type_with_constraint(const Type &t, bool scalars_are_vectors, VectorTypeConstraint constraint);
    llvm::Type *llvm_type_with_constraint(const Type &t, bool scalars_are_vectors, VectorTypeConstraint constraint, int vscale);

    /** Define a wrapper LLVM func that takes some arguments which Halide defines
     * and call inner LLVM intrinsic with an additional argument which LLVM requires. */
    llvm::Function *define_intrin_wrapper(const std::string &inner_name,
                                          const Type &ret_type,
                                          const std::string &mangled_name,
                                          const std::vector<Type> &arg_types,
                                          int intrinsic_flags,
                                          bool sve_intrinsic,
                                          int vscale);

    void init_module() override;
    void compile_func(const LoweredFunc &f,
                      const std::string &simple_name, const std::string &extern_name) override;

    /** Determine feasible vscale (vector_bits/128 or 0) by checking vector lanes used in the function.
     * Raise user_warning in case of not feasible */
    int check_feasible_vscale(int vector_bits,
                              const std::set<int> &lanes_used,
                              const std::string &streaming_or_none,
                              const std::string &simple_name);

    /** Nodes for which we want to emit specific ARM vector intrinsics */
    // @{
    void visit(const Cast *) override;
    void visit(const Add *) override;
    void visit(const Sub *) override;
    void visit(const Min *) override;
    void visit(const Max *) override;
    void visit(const Store *) override;
    void visit(const Load *) override;
    void visit(const Shuffle *) override;
    void visit(const Ramp *) override;
    void visit(const Call *) override;
    void visit(const LT *) override;
    void visit(const LE *) override;
    Value *call_overloaded_intrin(const Type &result_type, const std::string &name, const std::vector<Expr> &args) override;

    llvm::Type *get_vector_type_from_value(llvm::Value *vec_or_scalar, int n);
    Value *concat_vectors(const std::vector<llvm::Value *> &) override;
    Value *slice_vector(Value *vec, int start, int extent) override;
    Value *create_undef_vector_like(Value *ref_vec, int lanes);

    /** Extract a sub vector from a vector, all the elements in the sub vector must be in the src vector.
     * Specialized for scalable vector */
    Value *extract_scalable_vector(Value *vec, int start, int extract_size);

    /** Insert a vector into the "start" position of a base vector.
     * Specialized for scalable vector */
    Value *insert_scalable_vector(Value *base_vec, Value *new_vec, int start);

    Value *interleave_vectors(const std::vector<Value *> &) override;
    Value *shuffle_vectors(Value *a, Value *b, const std::vector<int> &indices) override;
    Value *shuffle_scalable_vectors_general(Value *a, Value *b, const std::vector<int> &indices);
    Value *codegen_shuffle_indices(int bits, const std::vector<int> &indices);
    Value *codegen_whilelt(int total_lanes, int start, int end);
    void codegen_vector_reduce(const VectorReduce *, const Expr &) override;
    bool codegen_matmul_vector_reduce(const VectorReduce *, const Expr &);
    bool codegen_dot_product_vector_reduce(const VectorReduce *, const Expr &);
    bool codegen_pairwise_vector_reduce(const VectorReduce *, const Expr &);
    bool codegen_across_vector_reduce(const VectorReduce *, const Expr &);
    // @}
    Type upgrade_type_for_arithmetic(const Type &t) const override;
    Type upgrade_type_for_argument_passing(const Type &t) const override;
    Type upgrade_type_for_storage(const Type &t) const override;

    /** Various patterns to peephole match against */
    struct Pattern {
        string intrin;  ///< Name of the intrinsic
        Expr pattern;   ///< The pattern to match against
        Pattern() = default;
        Pattern(const string &intrin, Expr p)
            : intrin(intrin), pattern(std::move(p)) {
        }
    };
    vector<Pattern> casts, calls, negations;

    int natural_vector_size(const Halide::Type &t) const;
    string mcpu_target() const override;
    string mcpu_tune() const override;
    string mattrs() const override;
    bool use_soft_float_abi() const override;
    int native_vector_bits() const override;
    int target_vscale() const override {
        return feasible_vscale;
    }

    // NEON can be disabled for older processors.
    bool simd_intrinsics_disabled() {
        return target.has_feature(Target::NoNEON) &&
               target_vscale() == 0;
    }

    bool is_float16_and_has_feature(const Type &t) const {
        // NOTE : t.is_float() returns true even in case of BFloat16. We don't include it for now.
        return t.code() == Type::Float && t.bits() == 16 && target.has_feature(Target::ARMFp16);
    }
    bool supports_call_as_float16(const Call *op) const override;

    /** Make predicate vector which starts with consecutive true followed by consecutive false */
    Expr make_vector_predicate_1s_0s(int true_lanes, int false_lanes) {
        internal_assert((true_lanes + false_lanes) != 0) << "CodeGen_ARM::make_vector_predicate_1s_0s called with total of 0 lanes.\n";
        if (true_lanes == 0) {
            return const_false(false_lanes);
        } else if (false_lanes == 0) {
            return const_true(true_lanes);
        } else {
            return Shuffle::make_concat({const_true(true_lanes), const_false(false_lanes)});
        }
    }

    friend struct DecomposeVectorShuffle<CodeGen_ARM, Value *>;

    int feasible_vscale = 0;
    IntrinsicsMap intrinsics_neon;
    IntrinsicsMap intrinsics_sve2;
    IntrinsicsMap intrinsics_streaming;
    IntrinsicsMap *effective_intrinsics;
    bool in_streaming = false;
};

CodeGen_ARM::CodeGen_ARM(const Target &target)
    : CodeGen_CPU(target) {

    // TODO(https://github.com/halide/Halide/issues/8088): See if
    // use_llvm_vp_intrinsics can replace architecture specific code in this
    // file, specifically in Load and Store visitors.  Depends on quality of
    // LLVM aarch64 backend lowering for these intrinsics on SVE2.

    // RADDHN - Add and narrow with rounding
    // These must come before other narrowing rounding shift patterns
    casts.emplace_back("rounding_add_narrow", i8(rounding_shift_right(wild_i16x_ + wild_i16x_, 8)));
    casts.emplace_back("rounding_add_narrow", u8(rounding_shift_right(wild_u16x_ + wild_u16x_, 8)));
    casts.emplace_back("rounding_add_narrow", i16(rounding_shift_right(wild_i32x_ + wild_i32x_, 16)));
    casts.emplace_back("rounding_add_narrow", u16(rounding_shift_right(wild_u32x_ + wild_u32x_, 16)));
    casts.emplace_back("rounding_add_narrow", i32(rounding_shift_right(wild_i64x_ + wild_i64x_, 32)));
    casts.emplace_back("rounding_add_narrow", u32(rounding_shift_right(wild_u64x_ + wild_u64x_, 32)));

    // RSUBHN - Add and narrow with rounding
    // These must come before other narrowing rounding shift patterns
    casts.emplace_back("rounding_sub_narrow", i8(rounding_shift_right(wild_i16x_ - wild_i16x_, 8)));
    casts.emplace_back("rounding_sub_narrow", u8(rounding_shift_right(wild_u16x_ - wild_u16x_, 8)));
    casts.emplace_back("rounding_sub_narrow", i16(rounding_shift_right(wild_i32x_ - wild_i32x_, 16)));
    casts.emplace_back("rounding_sub_narrow", u16(rounding_shift_right(wild_u32x_ - wild_u32x_, 16)));
    casts.emplace_back("rounding_sub_narrow", i32(rounding_shift_right(wild_i64x_ - wild_i64x_, 32)));
    casts.emplace_back("rounding_sub_narrow", u32(rounding_shift_right(wild_u64x_ - wild_u64x_, 32)));

    // QDMULH - Saturating doubling multiply keep high half
    calls.emplace_back("qdmulh", mul_shift_right(wild_i16x_, wild_i16x_, 15));
    calls.emplace_back("qdmulh", mul_shift_right(wild_i32x_, wild_i32x_, 31));

    // QRDMULH - Saturating doubling multiply keep high half with rounding
    calls.emplace_back("qrdmulh", rounding_mul_shift_right(wild_i16x_, wild_i16x_, 15));
    calls.emplace_back("qrdmulh", rounding_mul_shift_right(wild_i32x_, wild_i32x_, 31));

    // RSHRN - Rounding shift right narrow (by immediate in [1, output bits])
    casts.emplace_back("rounding_shift_right_narrow", i8(rounding_shift_right(wild_i16x_, wild_u16_)));
    casts.emplace_back("rounding_shift_right_narrow", u8(rounding_shift_right(wild_u16x_, wild_u16_)));
    casts.emplace_back("rounding_shift_right_narrow", u8(rounding_shift_right(wild_i16x_, wild_u16_)));
    casts.emplace_back("rounding_shift_right_narrow", i16(rounding_shift_right(wild_i32x_, wild_u32_)));
    casts.emplace_back("rounding_shift_right_narrow", u16(rounding_shift_right(wild_u32x_, wild_u32_)));
    casts.emplace_back("rounding_shift_right_narrow", u16(rounding_shift_right(wild_i32x_, wild_u32_)));
    casts.emplace_back("rounding_shift_right_narrow", i32(rounding_shift_right(wild_i64x_, wild_u64_)));
    casts.emplace_back("rounding_shift_right_narrow", u32(rounding_shift_right(wild_u64x_, wild_u64_)));
    casts.emplace_back("rounding_shift_right_narrow", u32(rounding_shift_right(wild_i64x_, wild_u64_)));

    // SHRN - Shift right narrow (by immediate in [1, output bits])
    casts.emplace_back("shift_right_narrow", i8(wild_i16x_ >> wild_u16_));
    casts.emplace_back("shift_right_narrow", u8(wild_u16x_ >> wild_u16_));
    casts.emplace_back("shift_right_narrow", i16(wild_i32x_ >> wild_u32_));
    casts.emplace_back("shift_right_narrow", u16(wild_u32x_ >> wild_u32_));
    casts.emplace_back("shift_right_narrow", i32(wild_i64x_ >> wild_u64_));
    casts.emplace_back("shift_right_narrow", u32(wild_u64x_ >> wild_u64_));

    // VCVTP/M/A
    casts.emplace_back("fp_to_int_floor", i32(floor(wild_f32x_)));
    casts.emplace_back("fp_to_int_floor", u32(floor(wild_f32x_)));
    casts.emplace_back("fp_to_int_ceil", i32(ceil(wild_f32x_)));
    casts.emplace_back("fp_to_int_ceil", u32(ceil(wild_f32x_)));
    casts.emplace_back("fp_to_int_round_half_away", i32(round_half_away(wild_f32x_)));
    casts.emplace_back("fp_to_int_round_half_away", u32(round_half_away(wild_f32x_)));

    // SQRSHL, UQRSHL - Saturating rounding shift left (by signed vector)
    // TODO: We need to match rounding shift right, and negate the RHS.

    // SQRSHRN, SQRSHRUN, UQRSHRN - Saturating rounding narrowing shift right narrow (by immediate in [1, output bits])
    calls.emplace_back("saturating_rounding_shift_right_narrow", i8_sat(rounding_shift_right(wild_i16x_, wild_u16_)));
    calls.emplace_back("saturating_rounding_shift_right_narrow", u8_sat(rounding_shift_right(wild_u16x_, wild_u16_)));
    calls.emplace_back("saturating_rounding_shift_right_narrow", u8_sat(rounding_shift_right(wild_i16x_, wild_u16_)));
    calls.emplace_back("saturating_rounding_shift_right_narrow", i16_sat(rounding_shift_right(wild_i32x_, wild_u32_)));
    calls.emplace_back("saturating_rounding_shift_right_narrow", u16_sat(rounding_shift_right(wild_u32x_, wild_u32_)));
    calls.emplace_back("saturating_rounding_shift_right_narrow", u16_sat(rounding_shift_right(wild_i32x_, wild_u32_)));
    calls.emplace_back("saturating_rounding_shift_right_narrow", i32_sat(rounding_shift_right(wild_i64x_, wild_u64_)));
    calls.emplace_back("saturating_rounding_shift_right_narrow", u32_sat(rounding_shift_right(wild_u64x_, wild_u64_)));
    calls.emplace_back("saturating_rounding_shift_right_narrow", u32_sat(rounding_shift_right(wild_i64x_, wild_u64_)));

    // SQSHL, UQSHL, SQSHLU - Saturating shift left by signed register.
    for (const Expr &rhs : {wild_i8x_, wild_u8x_}) {
        calls.emplace_back("saturating_shift_left", i8_sat(widening_shift_left(wild_i8x_, rhs)));
        calls.emplace_back("saturating_shift_left", u8_sat(widening_shift_left(wild_u8x_, rhs)));
        calls.emplace_back("saturating_shift_left", u8_sat(widening_shift_left(wild_i8x_, rhs)));
    }
    for (const Expr &rhs : {wild_i16x_, wild_u16x_}) {
        calls.emplace_back("saturating_shift_left", i16_sat(widening_shift_left(wild_i16x_, rhs)));
        calls.emplace_back("saturating_shift_left", u16_sat(widening_shift_left(wild_u16x_, rhs)));
        calls.emplace_back("saturating_shift_left", u16_sat(widening_shift_left(wild_i16x_, rhs)));
    }
    for (const Expr &rhs : {wild_i32x_, wild_u32x_}) {
        calls.emplace_back("saturating_shift_left", i32_sat(widening_shift_left(wild_i32x_, rhs)));
        calls.emplace_back("saturating_shift_left", u32_sat(widening_shift_left(wild_u32x_, rhs)));
        calls.emplace_back("saturating_shift_left", u32_sat(widening_shift_left(wild_i32x_, rhs)));
    }

    // SQSHRN, UQSHRN, SQRSHRUN Saturating narrowing shift right by an (by immediate in [1, output bits])
    calls.emplace_back("saturating_shift_right_narrow", i8_sat(wild_i16x_ >> wild_u16_));
    calls.emplace_back("saturating_shift_right_narrow", u8_sat(wild_u16x_ >> wild_u16_));
    calls.emplace_back("saturating_shift_right_narrow", u8_sat(wild_i16x_ >> wild_u16_));
    calls.emplace_back("saturating_shift_right_narrow", i16_sat(wild_i32x_ >> wild_u32_));
    calls.emplace_back("saturating_shift_right_narrow", u16_sat(wild_u32x_ >> wild_u32_));
    calls.emplace_back("saturating_shift_right_narrow", u16_sat(wild_i32x_ >> wild_u32_));
    calls.emplace_back("saturating_shift_right_narrow", i32_sat(wild_i64x_ >> wild_u64_));
    calls.emplace_back("saturating_shift_right_narrow", u32_sat(wild_u64x_ >> wild_u64_));
    calls.emplace_back("saturating_shift_right_narrow", u32_sat(wild_i64x_ >> wild_u64_));

    // SRSHL, URSHL - Rounding shift left (by signed vector)
    // These are already written as rounding_shift_left

    // SRSHR, URSHR - Rounding shift right (by immediate in [1, output bits])
    // These patterns are almost identity, we just need to strip off the broadcast.

    // SSHLL, USHLL - Shift left long (by immediate in [0, output bits - 1])
    // These patterns are almost identity, we just need to strip off the broadcast.

    // SQXTN, UQXTN, SQXTUN - Saturating narrow.
    calls.emplace_back("saturating_narrow", i8_sat(wild_i16x_));
    calls.emplace_back("saturating_narrow", u8_sat(wild_u16x_));
    calls.emplace_back("saturating_narrow", u8_sat(wild_i16x_));
    calls.emplace_back("saturating_narrow", i16_sat(wild_i32x_));
    calls.emplace_back("saturating_narrow", u16_sat(wild_u32x_));
    calls.emplace_back("saturating_narrow", u16_sat(wild_i32x_));
    calls.emplace_back("saturating_narrow", i32_sat(wild_i64x_));
    calls.emplace_back("saturating_narrow", u32_sat(wild_u64x_));
    calls.emplace_back("saturating_narrow", u32_sat(wild_i64x_));

    // SQNEG - Saturating negate
    negations.emplace_back("saturating_negate", -max(wild_i8x_, -127));
    negations.emplace_back("saturating_negate", -max(wild_i16x_, -32767));
    negations.emplace_back("saturating_negate", -max(wild_i32x_, -(0x7fffffff)));
}

constexpr int max_intrinsic_args = 4;

struct ArmIntrinsic {
    const char *arm32;
    const char *arm64;
    Type ret_type;
    const char *name;
    Type arg_types[max_intrinsic_args];
    int flags;
    enum {
        AllowUnsignedOp1 = 1 << 0,   // Generate a second version of the instruction with the second operand unsigned.
        HalfWidth = 1 << 1,          // This is a half-width instruction that should have a full width version generated as well.
        NoMangle = 1 << 2,           // Don't mangle this intrinsic name.
        MangleArgs = 1 << 3,         // Most intrinsics only mangle the return type. Some mangle the arguments instead.
        MangleRetArgs = 1 << 4,      // Most intrinsics only mangle the return type. Some mangle the return type and arguments instead.
        ScalarsAreVectors = 1 << 5,  // Some intrinsics have scalar arguments that are vector parameters :(
        SplitArg0 = 1 << 6,          // This intrinsic requires splitting the argument into the low and high halves.
        NoPrefix = 1 << 7,           // Don't prefix the intrinsic with llvm.*
        RequireFp16 = 1 << 8,        // Available only if Target has ARMFp16 feature
        Neon64Unavailable = 1 << 9,  // Unavailable for 64 bit NEON
        SveUnavailable = 1 << 10,    // Unavailable for SVE
        SveNoPredicate = 1 << 11,    // In SVE intrinsics, additional predicate argument is required as default, unless this flag is set.
        SveInactiveArg = 1 << 12,    // This intrinsic needs the additional argument for fallback value for the lanes inactivated by predicate.
        SveRequired = 1 << 13,       // This intrinsic requires SVE.
    };
};

const ArmIntrinsic intrinsic_defs[] = {
    // TODO(https://github.com/halide/Halide/issues/8093):
    // Some of the Arm intrinsic have the same name between Neon and SVE2 but with different behavior. For example,
    // widening, narrowing and pair-wise operations which are performed in even (top) and odd (bottom) lanes basis in SVE,
    // while in high and low lanes in Neon. Therefore, peep-hole code-gen with those SVE2 intrinsic is not enabled for now,
    // because additional interleaving/deinterleaveing would be required to restore the element order in a vector.

    {"vabs", "abs", UInt(8, 8), "abs", {Int(8, 8)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::SveInactiveArg},
    {"vabs", "abs", UInt(16, 4), "abs", {Int(16, 4)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::SveInactiveArg},
    {"vabs", "abs", UInt(32, 2), "abs", {Int(32, 2)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::SveInactiveArg},
    {"llvm.fabs", "llvm.fabs", Float(16, 4), "abs", {Float(16, 4)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::RequireFp16 | ArmIntrinsic::SveNoPredicate},
    {"llvm.fabs", "llvm.fabs", Float(32, 2), "abs", {Float(32, 2)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::SveNoPredicate},
    {"llvm.fabs", "llvm.fabs", Float(64, 2), "abs", {Float(64, 2)}, ArmIntrinsic::SveNoPredicate},
    {"llvm.fabs.f16", "llvm.fabs.f16", Float(16), "abs", {Float(16)}, ArmIntrinsic::RequireFp16 | ArmIntrinsic::NoMangle | ArmIntrinsic::SveNoPredicate},
    {"llvm.fabs.f32", "llvm.fabs.f32", Float(32), "abs", {Float(32)}, ArmIntrinsic::NoMangle | ArmIntrinsic::SveNoPredicate},
    {"llvm.fabs.f64", "llvm.fabs.f64", Float(64), "abs", {Float(64)}, ArmIntrinsic::NoMangle | ArmIntrinsic::SveNoPredicate},

    {"llvm.sqrt", "llvm.sqrt", Float(16, 4), "sqrt_f16", {Float(16, 4)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::RequireFp16 | ArmIntrinsic::SveNoPredicate},
    {"llvm.sqrt", "llvm.sqrt", Float(32, 2), "sqrt_f32", {Float(32, 2)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::SveNoPredicate},
    {"llvm.sqrt", "llvm.sqrt", Float(64, 2), "sqrt_f64", {Float(64, 2)}, ArmIntrinsic::SveNoPredicate},
    {"llvm.sqrt.f16", "llvm.sqrt.f16", Float(16), "sqrt_f16", {Float(16)}, ArmIntrinsic::RequireFp16 | ArmIntrinsic::NoMangle | ArmIntrinsic::SveNoPredicate},
    {"llvm.sqrt.f32", "llvm.sqrt.f32", Float(32), "sqrt_f32", {Float(32)}, ArmIntrinsic::NoMangle | ArmIntrinsic::SveNoPredicate},
    {"llvm.sqrt.f64", "llvm.sqrt.f64", Float(64), "sqrt_f64", {Float(64)}, ArmIntrinsic::NoMangle | ArmIntrinsic::SveNoPredicate},

    {"llvm.floor", "llvm.floor", Float(16, 4), "floor_f16", {Float(16, 4)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::RequireFp16 | ArmIntrinsic::SveNoPredicate},
    {"llvm.floor", "llvm.floor", Float(32, 2), "floor_f32", {Float(32, 2)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::SveNoPredicate},
    {"llvm.floor", "llvm.floor", Float(64, 2), "floor_f64", {Float(64, 2)}, ArmIntrinsic::SveNoPredicate},
    {"llvm.floor.f16", "llvm.floor.f16", Float(16), "floor_f16", {Float(16)}, ArmIntrinsic::RequireFp16 | ArmIntrinsic::NoMangle | ArmIntrinsic::SveNoPredicate},
    {"llvm.floor.f32", "llvm.floor.f32", Float(32), "floor_f32", {Float(32)}, ArmIntrinsic::NoMangle | ArmIntrinsic::SveNoPredicate},
    {"llvm.floor.f64", "llvm.floor.f64", Float(64), "floor_f64", {Float(64)}, ArmIntrinsic::NoMangle | ArmIntrinsic::SveNoPredicate},

    {"llvm.ceil", "llvm.ceil", Float(16, 4), "ceil_f16", {Float(16, 4)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::RequireFp16 | ArmIntrinsic::SveNoPredicate},
    {"llvm.ceil", "llvm.ceil", Float(32, 2), "ceil_f32", {Float(32, 2)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::SveNoPredicate},
    {"llvm.ceil", "llvm.ceil", Float(64, 2), "ceil_f64", {Float(64, 2)}, ArmIntrinsic::SveNoPredicate},
    {"llvm.ceil.f16", "llvm.ceil.f16", Float(16), "ceil_f16", {Float(16)}, ArmIntrinsic::RequireFp16 | ArmIntrinsic::NoMangle | ArmIntrinsic::SveNoPredicate},
    {"llvm.ceil.f32", "llvm.ceil.f32", Float(32), "ceil_f32", {Float(32)}, ArmIntrinsic::NoMangle | ArmIntrinsic::SveNoPredicate},
    {"llvm.ceil.f64", "llvm.ceil.f64", Float(64), "ceil_f64", {Float(64)}, ArmIntrinsic::NoMangle | ArmIntrinsic::SveNoPredicate},

    {"llvm.trunc", "llvm.trunc", Float(16, 4), "trunc_f16", {Float(16, 4)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::RequireFp16 | ArmIntrinsic::SveNoPredicate},
    {"llvm.trunc", "llvm.trunc", Float(32, 2), "trunc_f32", {Float(32, 2)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::SveNoPredicate},
    {"llvm.trunc", "llvm.trunc", Float(64, 2), "trunc_f64", {Float(64, 2)}, ArmIntrinsic::SveNoPredicate},
    {"llvm.trunc.f16", "llvm.trunc.f16", Float(16), "trunc_f16", {Float(16)}, ArmIntrinsic::RequireFp16 | ArmIntrinsic::NoMangle | ArmIntrinsic::SveNoPredicate},
    {"llvm.trunc.f32", "llvm.trunc.f32", Float(32), "trunc_f32", {Float(32)}, ArmIntrinsic::NoMangle | ArmIntrinsic::SveNoPredicate},
    {"llvm.trunc.f64", "llvm.trunc.f64", Float(64), "trunc_f64", {Float(64)}, ArmIntrinsic::NoMangle | ArmIntrinsic::SveNoPredicate},

    {"llvm.roundeven", "llvm.roundeven", Float(16, 4), "round", {Float(16, 4)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::RequireFp16 | ArmIntrinsic::SveNoPredicate},
    {"llvm.roundeven", "llvm.roundeven", Float(32, 2), "round", {Float(32, 2)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::SveNoPredicate},
    {"llvm.roundeven", "llvm.roundeven", Float(64, 2), "round", {Float(64, 2)}, ArmIntrinsic::SveNoPredicate},
    {"llvm.roundeven.f16", "llvm.roundeven.f16", Float(16), "round", {Float(16)}, ArmIntrinsic::RequireFp16 | ArmIntrinsic::NoMangle | ArmIntrinsic::SveNoPredicate},
    {"llvm.roundeven.f32", "llvm.roundeven.f32", Float(32), "round", {Float(32)}, ArmIntrinsic::NoMangle | ArmIntrinsic::SveNoPredicate},
    {"llvm.roundeven.f64", "llvm.roundeven.f64", Float(64), "round", {Float(64)}, ArmIntrinsic::NoMangle | ArmIntrinsic::SveNoPredicate},

    {"llvm.round", "llvm.round", Float(16, 4), "round_half_away", {Float(16, 4)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::RequireFp16 | ArmIntrinsic::SveNoPredicate},
    {"llvm.round", "llvm.round", Float(32, 2), "round_half_away", {Float(32, 2)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::SveNoPredicate},
    {"llvm.round", "llvm.round", Float(64, 2), "round_half_away", {Float(64, 2)}, ArmIntrinsic::SveNoPredicate},
    {"llvm.round.f16", "llvm.round.f16", Float(16), "round_half_away", {Float(16)}, ArmIntrinsic::RequireFp16 | ArmIntrinsic::NoMangle | ArmIntrinsic::SveNoPredicate},
    {"llvm.round.f32", "llvm.round.f32", Float(32), "round_half_away", {Float(32)}, ArmIntrinsic::NoMangle | ArmIntrinsic::SveNoPredicate},
    {"llvm.round.f64", "llvm.round.f64", Float(64), "round_half_away", {Float(64)}, ArmIntrinsic::NoMangle | ArmIntrinsic::SveNoPredicate},

    // SABD, UABD - Absolute difference
    {"vabds", "sabd", UInt(8, 8), "absd", {Int(8, 8), Int(8, 8)}, ArmIntrinsic::HalfWidth},
    {"vabdu", "uabd", UInt(8, 8), "absd", {UInt(8, 8), UInt(8, 8)}, ArmIntrinsic::HalfWidth},
    {"vabds", "sabd", UInt(16, 4), "absd", {Int(16, 4), Int(16, 4)}, ArmIntrinsic::HalfWidth},
    {"vabdu", "uabd", UInt(16, 4), "absd", {UInt(16, 4), UInt(16, 4)}, ArmIntrinsic::HalfWidth},
    {"vabds", "sabd", UInt(32, 2), "absd", {Int(32, 2), Int(32, 2)}, ArmIntrinsic::HalfWidth},
    {"vabdu", "uabd", UInt(32, 2), "absd", {UInt(32, 2), UInt(32, 2)}, ArmIntrinsic::HalfWidth},

    // SMULL, UMULL - Widening multiply
    {"vmulls", "smull", Int(16, 8), "widening_mul", {Int(8, 8), Int(8, 8)}, ArmIntrinsic::SveUnavailable},
    {"vmullu", "umull", UInt(16, 8), "widening_mul", {UInt(8, 8), UInt(8, 8)}, ArmIntrinsic::SveUnavailable},
    {"vmulls", "smull", Int(32, 4), "widening_mul", {Int(16, 4), Int(16, 4)}, ArmIntrinsic::SveUnavailable},
    {"vmullu", "umull", UInt(32, 4), "widening_mul", {UInt(16, 4), UInt(16, 4)}, ArmIntrinsic::SveUnavailable},
    {"vmulls", "smull", Int(64, 2), "widening_mul", {Int(32, 2), Int(32, 2)}, ArmIntrinsic::SveUnavailable},
    {"vmullu", "umull", UInt(64, 2), "widening_mul", {UInt(32, 2), UInt(32, 2)}, ArmIntrinsic::SveUnavailable},

    // SQADD, UQADD - Saturating add
    // On arm32, the ARM version of this seems to be missing on some configurations.
    // Rather than debug this, just use LLVM's saturating add intrinsic.
    {"llvm.sadd.sat", "sqadd", Int(8, 8), "saturating_add", {Int(8, 8), Int(8, 8)}, ArmIntrinsic::HalfWidth},
    {"llvm.uadd.sat", "uqadd", UInt(8, 8), "saturating_add", {UInt(8, 8), UInt(8, 8)}, ArmIntrinsic::HalfWidth},
    {"llvm.sadd.sat", "sqadd", Int(16, 4), "saturating_add", {Int(16, 4), Int(16, 4)}, ArmIntrinsic::HalfWidth},
    {"llvm.uadd.sat", "uqadd", UInt(16, 4), "saturating_add", {UInt(16, 4), UInt(16, 4)}, ArmIntrinsic::HalfWidth},
    {"llvm.sadd.sat", "sqadd", Int(32, 2), "saturating_add", {Int(32, 2), Int(32, 2)}, ArmIntrinsic::HalfWidth},
    {"llvm.uadd.sat", "uqadd", UInt(32, 2), "saturating_add", {UInt(32, 2), UInt(32, 2)}, ArmIntrinsic::HalfWidth},

    // SQSUB, UQSUB - Saturating subtract
    {"llvm.ssub.sat", "sqsub", Int(8, 8), "saturating_sub", {Int(8, 8), Int(8, 8)}, ArmIntrinsic::HalfWidth},
    {"llvm.usub.sat", "uqsub", UInt(8, 8), "saturating_sub", {UInt(8, 8), UInt(8, 8)}, ArmIntrinsic::HalfWidth},
    {"llvm.ssub.sat", "sqsub", Int(16, 4), "saturating_sub", {Int(16, 4), Int(16, 4)}, ArmIntrinsic::HalfWidth},
    {"llvm.usub.sat", "uqsub", UInt(16, 4), "saturating_sub", {UInt(16, 4), UInt(16, 4)}, ArmIntrinsic::HalfWidth},
    {"llvm.ssub.sat", "sqsub", Int(32, 2), "saturating_sub", {Int(32, 2), Int(32, 2)}, ArmIntrinsic::HalfWidth},
    {"llvm.usub.sat", "uqsub", UInt(32, 2), "saturating_sub", {UInt(32, 2), UInt(32, 2)}, ArmIntrinsic::HalfWidth},

    // SHADD, UHADD - Halving add
    {"vhadds", "shadd", Int(8, 8), "halving_add", {Int(8, 8), Int(8, 8)}, ArmIntrinsic::HalfWidth},
    {"vhaddu", "uhadd", UInt(8, 8), "halving_add", {UInt(8, 8), UInt(8, 8)}, ArmIntrinsic::HalfWidth},
    {"vhadds", "shadd", Int(16, 4), "halving_add", {Int(16, 4), Int(16, 4)}, ArmIntrinsic::HalfWidth},
    {"vhaddu", "uhadd", UInt(16, 4), "halving_add", {UInt(16, 4), UInt(16, 4)}, ArmIntrinsic::HalfWidth},
    {"vhadds", "shadd", Int(32, 2), "halving_add", {Int(32, 2), Int(32, 2)}, ArmIntrinsic::HalfWidth},
    {"vhaddu", "uhadd", UInt(32, 2), "halving_add", {UInt(32, 2), UInt(32, 2)}, ArmIntrinsic::HalfWidth},

    // SHSUB, UHSUB - Halving subtract
    {"vhsubs", "shsub", Int(8, 8), "halving_sub", {Int(8, 8), Int(8, 8)}, ArmIntrinsic::HalfWidth},
    {"vhsubu", "uhsub", UInt(8, 8), "halving_sub", {UInt(8, 8), UInt(8, 8)}, ArmIntrinsic::HalfWidth},
    {"vhsubs", "shsub", Int(16, 4), "halving_sub", {Int(16, 4), Int(16, 4)}, ArmIntrinsic::HalfWidth},
    {"vhsubu", "uhsub", UInt(16, 4), "halving_sub", {UInt(16, 4), UInt(16, 4)}, ArmIntrinsic::HalfWidth},
    {"vhsubs", "shsub", Int(32, 2), "halving_sub", {Int(32, 2), Int(32, 2)}, ArmIntrinsic::HalfWidth},
    {"vhsubu", "uhsub", UInt(32, 2), "halving_sub", {UInt(32, 2), UInt(32, 2)}, ArmIntrinsic::HalfWidth},

    // SRHADD, URHADD - Halving add with rounding
    {"vrhadds", "srhadd", Int(8, 8), "rounding_halving_add", {Int(8, 8), Int(8, 8)}, ArmIntrinsic::HalfWidth},
    {"vrhaddu", "urhadd", UInt(8, 8), "rounding_halving_add", {UInt(8, 8), UInt(8, 8)}, ArmIntrinsic::HalfWidth},
    {"vrhadds", "srhadd", Int(16, 4), "rounding_halving_add", {Int(16, 4), Int(16, 4)}, ArmIntrinsic::HalfWidth},
    {"vrhaddu", "urhadd", UInt(16, 4), "rounding_halving_add", {UInt(16, 4), UInt(16, 4)}, ArmIntrinsic::HalfWidth},
    {"vrhadds", "srhadd", Int(32, 2), "rounding_halving_add", {Int(32, 2), Int(32, 2)}, ArmIntrinsic::HalfWidth},
    {"vrhaddu", "urhadd", UInt(32, 2), "rounding_halving_add", {UInt(32, 2), UInt(32, 2)}, ArmIntrinsic::HalfWidth},

    // SMIN, UMIN, FMIN - Min
    {"vmins", "smin", Int(8, 8), "min", {Int(8, 8), Int(8, 8)}, ArmIntrinsic::HalfWidth},
    {"vminu", "umin", UInt(8, 8), "min", {UInt(8, 8), UInt(8, 8)}, ArmIntrinsic::HalfWidth},
    {"vmins", "smin", Int(16, 4), "min", {Int(16, 4), Int(16, 4)}, ArmIntrinsic::HalfWidth},
    {"vminu", "umin", UInt(16, 4), "min", {UInt(16, 4), UInt(16, 4)}, ArmIntrinsic::HalfWidth},
    {"vmins", "smin", Int(32, 2), "min", {Int(32, 2), Int(32, 2)}, ArmIntrinsic::HalfWidth},
    {"vminu", "umin", UInt(32, 2), "min", {UInt(32, 2), UInt(32, 2)}, ArmIntrinsic::HalfWidth},
    {nullptr, "smin", Int(64, 2), "min", {Int(64, 2), Int(64, 2)}, ArmIntrinsic::Neon64Unavailable},
    {nullptr, "umin", UInt(64, 2), "min", {UInt(64, 2), UInt(64, 2)}, ArmIntrinsic::Neon64Unavailable},
    {"vmins", "fmin", Float(16, 4), "min", {Float(16, 4), Float(16, 4)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::RequireFp16},
    {"vmins", "fmin", Float(32, 2), "min", {Float(32, 2), Float(32, 2)}, ArmIntrinsic::HalfWidth},
    {nullptr, "fmin", Float(64, 2), "min", {Float(64, 2), Float(64, 2)}},

    // FCVTZS, FCVTZU
    {nullptr, "fcvtzs", Int(16, 4), "fp_to_int", {Float(16, 4)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::MangleRetArgs | ArmIntrinsic::RequireFp16 | ArmIntrinsic::SveInactiveArg},
    {nullptr, "fcvtzu", UInt(16, 4), "fp_to_int", {Float(16, 4)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::MangleRetArgs | ArmIntrinsic::RequireFp16 | ArmIntrinsic::SveInactiveArg},
    {nullptr, "fcvtzs", Int(32, 2), "fp_to_int", {Float(32, 2)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::MangleRetArgs | ArmIntrinsic::SveInactiveArg},
    {nullptr, "fcvtzu", UInt(32, 2), "fp_to_int", {Float(32, 2)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::MangleRetArgs | ArmIntrinsic::SveInactiveArg},
    {nullptr, "fcvtzs", Int(64, 2), "fp_to_int", {Float(64, 2)}, ArmIntrinsic::MangleRetArgs | ArmIntrinsic::SveInactiveArg},
    {nullptr, "fcvtzu", UInt(64, 2), "fp_to_int", {Float(64, 2)}, ArmIntrinsic::MangleRetArgs | ArmIntrinsic::SveInactiveArg},

    // FCVTP/M. These only exist in armv8 and onwards, so we just skip them for
    // arm-32. LLVM doesn't seem to have intrinsics for them for SVE.
    {nullptr, "fcvtpu", UInt(32, 4), "fp_to_int_ceil", {Float(32, 4)}, ArmIntrinsic::MangleRetArgs | ArmIntrinsic::SveUnavailable},
    {nullptr, "fcvtmu", UInt(32, 4), "fp_to_int_floor", {Float(32, 4)}, ArmIntrinsic::MangleRetArgs | ArmIntrinsic::SveUnavailable},
    {nullptr, "fcvtps", Int(32, 4), "fp_to_int_ceil", {Float(32, 4)}, ArmIntrinsic::MangleRetArgs | ArmIntrinsic::SveUnavailable},
    {nullptr, "fcvtms", Int(32, 4), "fp_to_int_floor", {Float(32, 4)}, ArmIntrinsic::MangleRetArgs | ArmIntrinsic::SveUnavailable},
    {nullptr, "fcvtpu", UInt(32, 2), "fp_to_int_ceil", {Float(32, 2)}, ArmIntrinsic::MangleRetArgs | ArmIntrinsic::SveUnavailable},
    {nullptr, "fcvtmu", UInt(32, 2), "fp_to_int_floor", {Float(32, 2)}, ArmIntrinsic::MangleRetArgs | ArmIntrinsic::SveUnavailable},
    {nullptr, "fcvtps", Int(32, 2), "fp_to_int_ceil", {Float(32, 2)}, ArmIntrinsic::MangleRetArgs | ArmIntrinsic::SveUnavailable},
    {nullptr, "fcvtms", Int(32, 2), "fp_to_int_floor", {Float(32, 2)}, ArmIntrinsic::MangleRetArgs | ArmIntrinsic::SveUnavailable},
    {nullptr, "fcvtau", UInt(32, 4), "fp_to_int_round_half_away", {Float(32, 4)}, ArmIntrinsic::MangleRetArgs | ArmIntrinsic::SveUnavailable},
    {nullptr, "fcvtas", Int(32, 4), "fp_to_int_round_half_away", {Float(32, 4)}, ArmIntrinsic::MangleRetArgs | ArmIntrinsic::SveUnavailable},
    {nullptr, "fcvtau", UInt(32, 2), "fp_to_int_round_half_away", {Float(32, 2)}, ArmIntrinsic::MangleRetArgs | ArmIntrinsic::SveUnavailable},
    {nullptr, "fcvtas", Int(32, 2), "fp_to_int_round_half_away", {Float(32, 2)}, ArmIntrinsic::MangleRetArgs | ArmIntrinsic::SveUnavailable},

    // SMAX, UMAX, FMAX - Max
    {"vmaxs", "smax", Int(8, 8), "max", {Int(8, 8), Int(8, 8)}, ArmIntrinsic::HalfWidth},
    {"vmaxu", "umax", UInt(8, 8), "max", {UInt(8, 8), UInt(8, 8)}, ArmIntrinsic::HalfWidth},
    {"vmaxs", "smax", Int(16, 4), "max", {Int(16, 4), Int(16, 4)}, ArmIntrinsic::HalfWidth},
    {"vmaxu", "umax", UInt(16, 4), "max", {UInt(16, 4), UInt(16, 4)}, ArmIntrinsic::HalfWidth},
    {"vmaxs", "smax", Int(32, 2), "max", {Int(32, 2), Int(32, 2)}, ArmIntrinsic::HalfWidth},
    {"vmaxu", "umax", UInt(32, 2), "max", {UInt(32, 2), UInt(32, 2)}, ArmIntrinsic::HalfWidth},
    {nullptr, "smax", Int(64, 2), "max", {Int(64, 2), Int(64, 2)}, ArmIntrinsic::Neon64Unavailable},
    {nullptr, "umax", UInt(64, 2), "max", {UInt(64, 2), UInt(64, 2)}, ArmIntrinsic::Neon64Unavailable},
    {"vmaxs", "fmax", Float(16, 4), "max", {Float(16, 4), Float(16, 4)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::RequireFp16},
    {"vmaxs", "fmax", Float(32, 2), "max", {Float(32, 2), Float(32, 2)}, ArmIntrinsic::HalfWidth},
    {nullptr, "fmax", Float(64, 2), "max", {Float(64, 2), Float(64, 2)}},

    // NEG, FNEG
    {nullptr, "neg", Int(8, 16), "negate", {Int(8, 16)}, ArmIntrinsic::SveInactiveArg | ArmIntrinsic::Neon64Unavailable},
    {nullptr, "neg", Int(16, 8), "negate", {Int(16, 8)}, ArmIntrinsic::SveInactiveArg | ArmIntrinsic::Neon64Unavailable},
    {nullptr, "neg", Int(32, 4), "negate", {Int(32, 4)}, ArmIntrinsic::SveInactiveArg | ArmIntrinsic::Neon64Unavailable},
    {nullptr, "neg", Int(64, 2), "negate", {Int(64, 2)}, ArmIntrinsic::SveInactiveArg | ArmIntrinsic::Neon64Unavailable},

    // SQNEG, UQNEG - Saturating negation
    {"vqneg", "sqneg", Int(8, 8), "saturating_negate", {Int(8, 8)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::SveInactiveArg},
    {"vqneg", "sqneg", Int(16, 4), "saturating_negate", {Int(16, 4)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::SveInactiveArg},
    {"vqneg", "sqneg", Int(32, 2), "saturating_negate", {Int(32, 2)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::SveInactiveArg},
    {"vqneg", "sqneg", Int(64, 2), "saturating_negate", {Int(64, 2)}, ArmIntrinsic::SveInactiveArg},

    // SQXTN, UQXTN, SQXTUN - Saturating narrowing
    {"vqmovns", "sqxtn", Int(8, 8), "saturating_narrow", {Int(16, 8)}, ArmIntrinsic::SveUnavailable},
    {"vqmovnu", "uqxtn", UInt(8, 8), "saturating_narrow", {UInt(16, 8)}, ArmIntrinsic::SveUnavailable},
    {"vqmovnsu", "sqxtun", UInt(8, 8), "saturating_narrow", {Int(16, 8)}, ArmIntrinsic::SveUnavailable},
    {"vqmovns", "sqxtn", Int(16, 4), "saturating_narrow", {Int(32, 4)}, ArmIntrinsic::SveUnavailable},
    {"vqmovnu", "uqxtn", UInt(16, 4), "saturating_narrow", {UInt(32, 4)}, ArmIntrinsic::SveUnavailable},
    {"vqmovnsu", "sqxtun", UInt(16, 4), "saturating_narrow", {Int(32, 4)}, ArmIntrinsic::SveUnavailable},
    {"vqmovns", "sqxtn", Int(32, 2), "saturating_narrow", {Int(64, 2)}, ArmIntrinsic::SveUnavailable},
    {"vqmovnu", "uqxtn", UInt(32, 2), "saturating_narrow", {UInt(64, 2)}, ArmIntrinsic::SveUnavailable},
    {"vqmovnsu", "sqxtun", UInt(32, 2), "saturating_narrow", {Int(64, 2)}, ArmIntrinsic::SveUnavailable},

    // RSHRN - Rounding shift right narrow (by immediate in [1, output bits])
    // arm32 expects a vector RHS of the same type as the LHS except signed.
    {"vrshiftn", nullptr, Int(8, 8), "rounding_shift_right_narrow", {Int(16, 8), Int(16, 8)}},
    {"vrshiftn", nullptr, UInt(8, 8), "rounding_shift_right_narrow", {UInt(16, 8), Int(16, 8)}},
    {"vrshiftn", nullptr, Int(16, 4), "rounding_shift_right_narrow", {Int(32, 4), Int(32, 4)}},
    {"vrshiftn", nullptr, UInt(16, 4), "rounding_shift_right_narrow", {UInt(32, 4), Int(32, 4)}},
    {"vrshiftn", nullptr, Int(32, 2), "rounding_shift_right_narrow", {Int(64, 2), Int(64, 2)}},
    {"vrshiftn", nullptr, UInt(32, 2), "rounding_shift_right_narrow", {UInt(64, 2), Int(64, 2)}},

    // arm64 expects a 32-bit constant.
    {nullptr, "rshrn", Int(8, 8), "rounding_shift_right_narrow", {Int(16, 8), UInt(32)}, ArmIntrinsic::SveUnavailable},
    {nullptr, "rshrn", UInt(8, 8), "rounding_shift_right_narrow", {UInt(16, 8), UInt(32)}, ArmIntrinsic::SveUnavailable},
    {nullptr, "rshrn", Int(16, 4), "rounding_shift_right_narrow", {Int(32, 4), UInt(32)}, ArmIntrinsic::SveUnavailable},
    {nullptr, "rshrn", UInt(16, 4), "rounding_shift_right_narrow", {UInt(32, 4), UInt(32)}, ArmIntrinsic::SveUnavailable},
    {nullptr, "rshrn", Int(32, 2), "rounding_shift_right_narrow", {Int(64, 2), UInt(32)}, ArmIntrinsic::SveUnavailable},
    {nullptr, "rshrn", UInt(32, 2), "rounding_shift_right_narrow", {UInt(64, 2), UInt(32)}, ArmIntrinsic::SveUnavailable},

    // SHRN - Shift right narrow (by immediate in [1, output bits])
    // LLVM pattern matches these.

    // SQRSHL, UQRSHL - Saturating rounding shift left (by signed vector)
    {"vqrshifts", "sqrshl", Int(8, 8), "saturating_rounding_shift_left", {Int(8, 8), Int(8, 8)}, ArmIntrinsic::SveUnavailable},
    {"vqrshiftu", "uqrshl", UInt(8, 8), "saturating_rounding_shift_left", {UInt(8, 8), Int(8, 8)}, ArmIntrinsic::SveUnavailable},
    {"vqrshifts", "sqrshl", Int(16, 4), "saturating_rounding_shift_left", {Int(16, 4), Int(16, 4)}, ArmIntrinsic::SveUnavailable},
    {"vqrshiftu", "uqrshl", UInt(16, 4), "saturating_rounding_shift_left", {UInt(16, 4), Int(16, 4)}, ArmIntrinsic::SveUnavailable},
    {"vqrshifts", "sqrshl", Int(32, 2), "saturating_rounding_shift_left", {Int(32, 2), Int(32, 2)}, ArmIntrinsic::SveUnavailable},
    {"vqrshiftu", "uqrshl", UInt(32, 2), "saturating_rounding_shift_left", {UInt(32, 2), Int(32, 2)}, ArmIntrinsic::SveUnavailable},
    {"vqrshifts", "sqrshl", Int(64, 2), "saturating_rounding_shift_left", {Int(64, 2), Int(64, 2)}, ArmIntrinsic::SveUnavailable},
    {"vqrshiftu", "uqrshl", UInt(64, 2), "saturating_rounding_shift_left", {UInt(64, 2), Int(64, 2)}, ArmIntrinsic::SveUnavailable},

    // SQRSHRN, UQRSHRN, SQRSHRUN - Saturating rounding narrowing shift right (by immediate in [1, output bits])
    // arm32 expects a vector RHS of the same type as the LHS except signed.
    {"vqrshiftns", nullptr, Int(8, 8), "saturating_rounding_shift_right_narrow", {Int(16, 8), Int(16, 8)}, ArmIntrinsic::SveUnavailable},
    {"vqrshiftnu", nullptr, UInt(8, 8), "saturating_rounding_shift_right_narrow", {UInt(16, 8), Int(16, 8)}, ArmIntrinsic::SveUnavailable},
    {"vqrshiftnsu", nullptr, UInt(8, 8), "saturating_rounding_shift_right_narrow", {Int(16, 8), Int(16, 8)}, ArmIntrinsic::SveUnavailable},
    {"vqrshiftns", nullptr, Int(16, 4), "saturating_rounding_shift_right_narrow", {Int(32, 4), Int(32, 4)}, ArmIntrinsic::SveUnavailable},
    {"vqrshiftnu", nullptr, UInt(16, 4), "saturating_rounding_shift_right_narrow", {UInt(32, 4), Int(32, 4)}, ArmIntrinsic::SveUnavailable},
    {"vqrshiftnsu", nullptr, UInt(16, 4), "saturating_rounding_shift_right_narrow", {Int(32, 4), Int(32, 4)}, ArmIntrinsic::SveUnavailable},
    {"vqrshiftns", nullptr, Int(32, 2), "saturating_rounding_shift_right_narrow", {Int(64, 2), Int(64, 2)}, ArmIntrinsic::SveUnavailable},
    {"vqrshiftnu", nullptr, UInt(32, 2), "saturating_rounding_shift_right_narrow", {UInt(64, 2), Int(64, 2)}, ArmIntrinsic::SveUnavailable},
    {"vqrshiftnsu", nullptr, UInt(32, 2), "saturating_rounding_shift_right_narrow", {Int(64, 2), Int(64, 2)}, ArmIntrinsic::SveUnavailable},

    // arm64 expects a 32-bit constant.
    {nullptr, "sqrshrn", Int(8, 8), "saturating_rounding_shift_right_narrow", {Int(16, 8), UInt(32)}, ArmIntrinsic::SveUnavailable},
    {nullptr, "uqrshrn", UInt(8, 8), "saturating_rounding_shift_right_narrow", {UInt(16, 8), UInt(32)}, ArmIntrinsic::SveUnavailable},
    {nullptr, "sqrshrun", UInt(8, 8), "saturating_rounding_shift_right_narrow", {Int(16, 8), UInt(32)}, ArmIntrinsic::SveUnavailable},
    {nullptr, "sqrshrn", Int(16, 4), "saturating_rounding_shift_right_narrow", {Int(32, 4), UInt(32)}, ArmIntrinsic::SveUnavailable},
    {nullptr, "uqrshrn", UInt(16, 4), "saturating_rounding_shift_right_narrow", {UInt(32, 4), UInt(32)}, ArmIntrinsic::SveUnavailable},
    {nullptr, "sqrshrun", UInt(16, 4), "saturating_rounding_shift_right_narrow", {Int(32, 4), UInt(32)}, ArmIntrinsic::SveUnavailable},
    {nullptr, "sqrshrn", Int(32, 2), "saturating_rounding_shift_right_narrow", {Int(64, 2), UInt(32)}, ArmIntrinsic::SveUnavailable},
    {nullptr, "uqrshrn", UInt(32, 2), "saturating_rounding_shift_right_narrow", {UInt(64, 2), UInt(32)}, ArmIntrinsic::SveUnavailable},
    {nullptr, "sqrshrun", UInt(32, 2), "saturating_rounding_shift_right_narrow", {Int(64, 2), UInt(32)}, ArmIntrinsic::SveUnavailable},

    // SQSHL, UQSHL, SQSHLU - Saturating shift left by signed register.
    // There is also an immediate version of this - hopefully LLVM does this matching when appropriate.
    {"vqshifts", "sqshl", Int(8, 8), "saturating_shift_left", {Int(8, 8), Int(8, 8)}, ArmIntrinsic::AllowUnsignedOp1 | ArmIntrinsic::HalfWidth},
    {"vqshiftu", "uqshl", UInt(8, 8), "saturating_shift_left", {UInt(8, 8), Int(8, 8)}, ArmIntrinsic::AllowUnsignedOp1 | ArmIntrinsic::HalfWidth},
    {"vqshiftsu", "sqshlu", UInt(8, 8), "saturating_shift_left", {Int(8, 8), Int(8, 8)}, ArmIntrinsic::AllowUnsignedOp1 | ArmIntrinsic::HalfWidth | ArmIntrinsic::SveUnavailable},
    {"vqshifts", "sqshl", Int(16, 4), "saturating_shift_left", {Int(16, 4), Int(16, 4)}, ArmIntrinsic::AllowUnsignedOp1 | ArmIntrinsic::HalfWidth},
    {"vqshiftu", "uqshl", UInt(16, 4), "saturating_shift_left", {UInt(16, 4), Int(16, 4)}, ArmIntrinsic::AllowUnsignedOp1 | ArmIntrinsic::HalfWidth},
    {"vqshiftsu", "sqshlu", UInt(16, 4), "saturating_shift_left", {Int(16, 4), Int(16, 4)}, ArmIntrinsic::AllowUnsignedOp1 | ArmIntrinsic::HalfWidth | ArmIntrinsic::SveUnavailable},
    {"vqshifts", "sqshl", Int(32, 2), "saturating_shift_left", {Int(32, 2), Int(32, 2)}, ArmIntrinsic::AllowUnsignedOp1 | ArmIntrinsic::HalfWidth},
    {"vqshiftu", "uqshl", UInt(32, 2), "saturating_shift_left", {UInt(32, 2), Int(32, 2)}, ArmIntrinsic::AllowUnsignedOp1 | ArmIntrinsic::HalfWidth},
    {"vqshiftsu", "sqshlu", UInt(32, 2), "saturating_shift_left", {Int(32, 2), Int(32, 2)}, ArmIntrinsic::AllowUnsignedOp1 | ArmIntrinsic::HalfWidth | ArmIntrinsic::SveUnavailable},
    {"vqshifts", "sqshl", Int(64, 2), "saturating_shift_left", {Int(64, 2), Int(64, 2)}, ArmIntrinsic::AllowUnsignedOp1},
    {"vqshiftu", "uqshl", UInt(64, 2), "saturating_shift_left", {UInt(64, 2), Int(64, 2)}, ArmIntrinsic::AllowUnsignedOp1},
    {"vqshiftsu", "sqshlu", UInt(64, 2), "saturating_shift_left", {Int(64, 2), Int(64, 2)}, ArmIntrinsic::AllowUnsignedOp1 | ArmIntrinsic::SveUnavailable},

    // SQSHRN, UQSHRN, SQRSHRUN Saturating narrowing shift right by an (by immediate in [1, output bits])
    // arm32 expects a vector RHS of the same type as the LHS.
    {"vqshiftns", nullptr, Int(8, 8), "saturating_shift_right_narrow", {Int(16, 8), Int(16, 8)}},
    {"vqshiftnu", nullptr, UInt(8, 8), "saturating_shift_right_narrow", {UInt(16, 8), Int(16, 8)}},
    {"vqshiftns", nullptr, Int(16, 4), "saturating_shift_right_narrow", {Int(32, 4), Int(32, 4)}},
    {"vqshiftnu", nullptr, UInt(16, 4), "saturating_shift_right_narrow", {UInt(32, 4), Int(32, 4)}},
    {"vqshiftns", nullptr, Int(32, 2), "saturating_shift_right_narrow", {Int(64, 2), Int(64, 2)}},
    {"vqshiftnu", nullptr, UInt(32, 2), "saturating_shift_right_narrow", {UInt(64, 2), Int(64, 2)}},
    {"vqshiftnsu", nullptr, UInt(8, 8), "saturating_shift_right_narrow", {Int(16, 8), Int(16, 8)}},
    {"vqshiftnsu", nullptr, UInt(16, 4), "saturating_shift_right_narrow", {Int(32, 4), Int(32, 4)}},
    {"vqshiftnsu", nullptr, UInt(32, 2), "saturating_shift_right_narrow", {Int(64, 2), Int(64, 2)}},

    // arm64 expects a 32-bit constant.
    {nullptr, "sqshrn", Int(8, 8), "saturating_shift_right_narrow", {Int(16, 8), UInt(32)}, ArmIntrinsic::SveUnavailable},
    {nullptr, "uqshrn", UInt(8, 8), "saturating_shift_right_narrow", {UInt(16, 8), UInt(32)}, ArmIntrinsic::SveUnavailable},
    {nullptr, "sqshrn", Int(16, 4), "saturating_shift_right_narrow", {Int(32, 4), UInt(32)}, ArmIntrinsic::SveUnavailable},
    {nullptr, "uqshrn", UInt(16, 4), "saturating_shift_right_narrow", {UInt(32, 4), UInt(32)}, ArmIntrinsic::SveUnavailable},
    {nullptr, "sqshrn", Int(32, 2), "saturating_shift_right_narrow", {Int(64, 2), UInt(32)}, ArmIntrinsic::SveUnavailable},
    {nullptr, "uqshrn", UInt(32, 2), "saturating_shift_right_narrow", {UInt(64, 2), UInt(32)}, ArmIntrinsic::SveUnavailable},
    {nullptr, "sqshrun", UInt(8, 8), "saturating_shift_right_narrow", {Int(16, 8), UInt(32)}, ArmIntrinsic::SveUnavailable},
    {nullptr, "sqshrun", UInt(16, 4), "saturating_shift_right_narrow", {Int(32, 4), UInt(32)}, ArmIntrinsic::SveUnavailable},
    {nullptr, "sqshrun", UInt(32, 2), "saturating_shift_right_narrow", {Int(64, 2), UInt(32)}, ArmIntrinsic::SveUnavailable},

    // SRSHL, URSHL - Rounding shift left (by signed vector)
    {"vrshifts", "srshl", Int(8, 8), "rounding_shift_left", {Int(8, 8), Int(8, 8)}, ArmIntrinsic::HalfWidth},
    {"vrshiftu", "urshl", UInt(8, 8), "rounding_shift_left", {UInt(8, 8), Int(8, 8)}, ArmIntrinsic::HalfWidth},
    {"vrshifts", "srshl", Int(16, 4), "rounding_shift_left", {Int(16, 4), Int(16, 4)}, ArmIntrinsic::HalfWidth},
    {"vrshiftu", "urshl", UInt(16, 4), "rounding_shift_left", {UInt(16, 4), Int(16, 4)}, ArmIntrinsic::HalfWidth},
    {"vrshifts", "srshl", Int(32, 2), "rounding_shift_left", {Int(32, 2), Int(32, 2)}, ArmIntrinsic::HalfWidth},
    {"vrshiftu", "urshl", UInt(32, 2), "rounding_shift_left", {UInt(32, 2), Int(32, 2)}, ArmIntrinsic::HalfWidth},
    {"vrshifts", "srshl", Int(64, 2), "rounding_shift_left", {Int(64, 2), Int(64, 2)}},
    {"vrshiftu", "urshl", UInt(64, 2), "rounding_shift_left", {UInt(64, 2), Int(64, 2)}},

    // SSHL, USHL - Shift left (by signed vector)
    // In SVE, no equivalent is found, though there are rounding, saturating, or widening versions.
    {"vshifts", "sshl", Int(8, 8), "shift_left", {Int(8, 8), Int(8, 8)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::SveUnavailable},
    {"vshiftu", "ushl", UInt(8, 8), "shift_left", {UInt(8, 8), Int(8, 8)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::SveUnavailable},
    {"vshifts", "sshl", Int(16, 4), "shift_left", {Int(16, 4), Int(16, 4)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::SveUnavailable},
    {"vshiftu", "ushl", UInt(16, 4), "shift_left", {UInt(16, 4), Int(16, 4)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::SveUnavailable},
    {"vshifts", "sshl", Int(32, 2), "shift_left", {Int(32, 2), Int(32, 2)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::SveUnavailable},
    {"vshiftu", "ushl", UInt(32, 2), "shift_left", {UInt(32, 2), Int(32, 2)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::SveUnavailable},
    {"vshifts", "sshl", Int(64, 2), "shift_left", {Int(64, 2), Int(64, 2)}, ArmIntrinsic::SveUnavailable},
    {"vshiftu", "ushl", UInt(64, 2), "shift_left", {UInt(64, 2), Int(64, 2)}, ArmIntrinsic::SveUnavailable},

    // SRSHR, URSHR - Rounding shift right (by immediate in [1, output bits])
    // LLVM wants these expressed as SRSHL by negative amounts.

    // SSHLL, USHLL - Shift left long (by immediate in [0, output bits - 1])
    // LLVM pattern matches these for us.

    // RADDHN - Add and narrow with rounding.
    {"vraddhn", "raddhn", Int(8, 8), "rounding_add_narrow", {Int(16, 8), Int(16, 8)}, ArmIntrinsic::SveUnavailable},
    {"vraddhn", "raddhn", UInt(8, 8), "rounding_add_narrow", {UInt(16, 8), UInt(16, 8)}, ArmIntrinsic::SveUnavailable},
    {"vraddhn", "raddhn", Int(16, 4), "rounding_add_narrow", {Int(32, 4), Int(32, 4)}, ArmIntrinsic::SveUnavailable},
    {"vraddhn", "raddhn", UInt(16, 4), "rounding_add_narrow", {UInt(32, 4), UInt(32, 4)}, ArmIntrinsic::SveUnavailable},
    {"vraddhn", "raddhn", Int(32, 2), "rounding_add_narrow", {Int(64, 2), Int(64, 2)}, ArmIntrinsic::SveUnavailable},
    {"vraddhn", "raddhn", UInt(32, 2), "rounding_add_narrow", {UInt(64, 2), UInt(64, 2)}, ArmIntrinsic::SveUnavailable},

    // RSUBHN - Sub and narrow with rounding.
    {"vrsubhn", "rsubhn", Int(8, 8), "rounding_sub_narrow", {Int(16, 8), Int(16, 8)}, ArmIntrinsic::SveUnavailable},
    {"vrsubhn", "rsubhn", UInt(8, 8), "rounding_sub_narrow", {UInt(16, 8), UInt(16, 8)}, ArmIntrinsic::SveUnavailable},
    {"vrsubhn", "rsubhn", Int(16, 4), "rounding_sub_narrow", {Int(32, 4), Int(32, 4)}, ArmIntrinsic::SveUnavailable},
    {"vrsubhn", "rsubhn", UInt(16, 4), "rounding_sub_narrow", {UInt(32, 4), UInt(32, 4)}, ArmIntrinsic::SveUnavailable},
    {"vrsubhn", "rsubhn", Int(32, 2), "rounding_sub_narrow", {Int(64, 2), Int(64, 2)}, ArmIntrinsic::SveUnavailable},
    {"vrsubhn", "rsubhn", UInt(32, 2), "rounding_sub_narrow", {UInt(64, 2), UInt(64, 2)}, ArmIntrinsic::SveUnavailable},

    // SQDMULH - Saturating doubling multiply keep high half.
    {"vqdmulh", "sqdmulh", Int(16, 4), "qdmulh", {Int(16, 4), Int(16, 4)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::SveNoPredicate},
    {"vqdmulh", "sqdmulh", Int(32, 2), "qdmulh", {Int(32, 2), Int(32, 2)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::SveNoPredicate},

    // SQRDMULH - Saturating doubling multiply keep high half with rounding.
    {"vqrdmulh", "sqrdmulh", Int(16, 4), "qrdmulh", {Int(16, 4), Int(16, 4)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::SveNoPredicate},
    {"vqrdmulh", "sqrdmulh", Int(32, 2), "qrdmulh", {Int(32, 2), Int(32, 2)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::SveNoPredicate},

    // PADD - Pairwise add.
    // 32-bit only has half-width versions.
    {"vpadd", nullptr, Int(8, 8), "pairwise_add", {Int(8, 16)}, ArmIntrinsic::SplitArg0},
    {"vpadd", nullptr, UInt(8, 8), "pairwise_add", {UInt(8, 16)}, ArmIntrinsic::SplitArg0},
    {"vpadd", nullptr, Int(16, 4), "pairwise_add", {Int(16, 8)}, ArmIntrinsic::SplitArg0},
    {"vpadd", nullptr, UInt(16, 4), "pairwise_add", {UInt(16, 8)}, ArmIntrinsic::SplitArg0},
    {"vpadd", nullptr, Int(32, 2), "pairwise_add", {Int(32, 4)}, ArmIntrinsic::SplitArg0},
    {"vpadd", nullptr, UInt(32, 2), "pairwise_add", {UInt(32, 4)}, ArmIntrinsic::SplitArg0},
    {"vpadd", nullptr, Float(32, 2), "pairwise_add", {Float(32, 4)}, ArmIntrinsic::SplitArg0},
    {"vpadd", nullptr, Float(16, 4), "pairwise_add", {Float(16, 8)}, ArmIntrinsic::SplitArg0 | ArmIntrinsic::RequireFp16},

    {nullptr, "addp", Int(8, 8), "pairwise_add", {Int(8, 16)}, ArmIntrinsic::SplitArg0 | ArmIntrinsic::HalfWidth | ArmIntrinsic::SveUnavailable},
    {nullptr, "addp", UInt(8, 8), "pairwise_add", {UInt(8, 16)}, ArmIntrinsic::SplitArg0 | ArmIntrinsic::HalfWidth | ArmIntrinsic::SveUnavailable},
    {nullptr, "addp", Int(16, 4), "pairwise_add", {Int(16, 8)}, ArmIntrinsic::SplitArg0 | ArmIntrinsic::HalfWidth | ArmIntrinsic::SveUnavailable},
    {nullptr, "addp", UInt(16, 4), "pairwise_add", {UInt(16, 8)}, ArmIntrinsic::SplitArg0 | ArmIntrinsic::HalfWidth | ArmIntrinsic::SveUnavailable},
    {nullptr, "addp", Int(32, 2), "pairwise_add", {Int(32, 4)}, ArmIntrinsic::SplitArg0 | ArmIntrinsic::HalfWidth | ArmIntrinsic::SveUnavailable},
    {nullptr, "addp", UInt(32, 2), "pairwise_add", {UInt(32, 4)}, ArmIntrinsic::SplitArg0 | ArmIntrinsic::HalfWidth | ArmIntrinsic::SveUnavailable},
    {nullptr, "addp", Int(64, 2), "pairwise_add", {Int(64, 4)}, ArmIntrinsic::SplitArg0 | ArmIntrinsic::SveUnavailable},
    {nullptr, "addp", UInt(64, 2), "pairwise_add", {UInt(64, 4)}, ArmIntrinsic::SplitArg0 | ArmIntrinsic::SveUnavailable},
    {nullptr, "faddp", Float(32, 2), "pairwise_add", {Float(32, 4)}, ArmIntrinsic::SplitArg0 | ArmIntrinsic::HalfWidth | ArmIntrinsic::SveUnavailable},
    {nullptr, "faddp", Float(64, 2), "pairwise_add", {Float(64, 4)}, ArmIntrinsic::SplitArg0 | ArmIntrinsic::SveUnavailable},
    {nullptr, "faddp", Float(16, 4), "pairwise_add", {Float(16, 8)}, ArmIntrinsic::SplitArg0 | ArmIntrinsic::HalfWidth | ArmIntrinsic::RequireFp16 | ArmIntrinsic::SveUnavailable},

    // SADDLP, UADDLP - Pairwise add long.
    {"vpaddls", "saddlp", Int(16, 4), "pairwise_widening_add", {Int(8, 8)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::MangleRetArgs | ArmIntrinsic::SveUnavailable},
    {"vpaddlu", "uaddlp", UInt(16, 4), "pairwise_widening_add", {UInt(8, 8)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::MangleRetArgs | ArmIntrinsic::SveUnavailable},
    {"vpaddlu", "uaddlp", Int(16, 4), "pairwise_widening_add", {UInt(8, 8)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::MangleRetArgs | ArmIntrinsic::SveUnavailable},
    {"vpaddls", "saddlp", Int(32, 2), "pairwise_widening_add", {Int(16, 4)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::MangleRetArgs | ArmIntrinsic::SveUnavailable},
    {"vpaddlu", "uaddlp", UInt(32, 2), "pairwise_widening_add", {UInt(16, 4)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::MangleRetArgs | ArmIntrinsic::SveUnavailable},
    {"vpaddlu", "uaddlp", Int(32, 2), "pairwise_widening_add", {UInt(16, 4)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::MangleRetArgs | ArmIntrinsic::SveUnavailable},
    {"vpaddls", "saddlp", Int(64, 1), "pairwise_widening_add", {Int(32, 2)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::MangleRetArgs | ArmIntrinsic::ScalarsAreVectors | ArmIntrinsic::SveUnavailable},
    {"vpaddlu", "uaddlp", UInt(64, 1), "pairwise_widening_add", {UInt(32, 2)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::MangleRetArgs | ArmIntrinsic::ScalarsAreVectors | ArmIntrinsic::SveUnavailable},
    {"vpaddlu", "uaddlp", Int(64, 1), "pairwise_widening_add", {UInt(32, 2)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::MangleRetArgs | ArmIntrinsic::ScalarsAreVectors | ArmIntrinsic::SveUnavailable},

    // SPADAL, UPADAL - Pairwise add and accumulate long.
    {"vpadals", "sadalp", Int(16, 4), "pairwise_widening_add_accumulate", {Int(16, 4), Int(8, 8)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::MangleArgs | ArmIntrinsic::Neon64Unavailable},
    {"vpadalu", "uadalp", UInt(16, 4), "pairwise_widening_add_accumulate", {UInt(16, 4), UInt(8, 8)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::MangleArgs | ArmIntrinsic::Neon64Unavailable},
    {"vpadalu", "uadalp", Int(16, 4), "pairwise_widening_add_accumulate", {Int(16, 4), UInt(8, 8)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::MangleArgs | ArmIntrinsic::Neon64Unavailable},
    {"vpadals", "sadalp", Int(32, 2), "pairwise_widening_add_accumulate", {Int(32, 2), Int(16, 4)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::MangleArgs | ArmIntrinsic::Neon64Unavailable},
    {"vpadalu", "uadalp", UInt(32, 2), "pairwise_widening_add_accumulate", {UInt(32, 2), UInt(16, 4)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::MangleArgs | ArmIntrinsic::Neon64Unavailable},
    {"vpadalu", "uadalp", Int(32, 2), "pairwise_widening_add_accumulate", {Int(32, 2), UInt(16, 4)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::MangleArgs | ArmIntrinsic::Neon64Unavailable},
    {"vpadals", "sadalp", Int(64, 1), "pairwise_widening_add_accumulate", {Int(64, 1), Int(32, 2)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::MangleArgs | ArmIntrinsic::ScalarsAreVectors | ArmIntrinsic::Neon64Unavailable},
    {"vpadalu", "uadalp", UInt(64, 1), "pairwise_widening_add_accumulate", {UInt(64, 1), UInt(32, 2)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::MangleArgs | ArmIntrinsic::ScalarsAreVectors | ArmIntrinsic::Neon64Unavailable},
    {"vpadalu", "uadalp", Int(64, 1), "pairwise_widening_add_accumulate", {Int(64, 1), UInt(32, 2)}, ArmIntrinsic::HalfWidth | ArmIntrinsic::MangleArgs | ArmIntrinsic::ScalarsAreVectors | ArmIntrinsic::Neon64Unavailable},

    // SMAXP, UMAXP, FMAXP - Pairwise max.
    {nullptr, "smaxp", Int(8, 8), "pairwise_max", {Int(8, 16)}, ArmIntrinsic::SplitArg0 | ArmIntrinsic::HalfWidth | ArmIntrinsic::SveUnavailable},
    {nullptr, "umaxp", UInt(8, 8), "pairwise_max", {UInt(8, 16)}, ArmIntrinsic::SplitArg0 | ArmIntrinsic::HalfWidth | ArmIntrinsic::SveUnavailable},
    {nullptr, "smaxp", Int(16, 4), "pairwise_max", {Int(16, 8)}, ArmIntrinsic::SplitArg0 | ArmIntrinsic::HalfWidth | ArmIntrinsic::SveUnavailable},
    {nullptr, "umaxp", UInt(16, 4), "pairwise_max", {UInt(16, 8)}, ArmIntrinsic::SplitArg0 | ArmIntrinsic::HalfWidth | ArmIntrinsic::SveUnavailable},
    {nullptr, "smaxp", Int(32, 2), "pairwise_max", {Int(32, 4)}, ArmIntrinsic::SplitArg0 | ArmIntrinsic::HalfWidth | ArmIntrinsic::SveUnavailable},
    {nullptr, "umaxp", UInt(32, 2), "pairwise_max", {UInt(32, 4)}, ArmIntrinsic::SplitArg0 | ArmIntrinsic::HalfWidth | ArmIntrinsic::SveUnavailable},
    {nullptr, "fmaxp", Float(32, 2), "pairwise_max", {Float(32, 4)}, ArmIntrinsic::SplitArg0 | ArmIntrinsic::HalfWidth | ArmIntrinsic::SveUnavailable},
    {nullptr, "fmaxp", Float(16, 4), "pairwise_max", {Float(16, 8)}, ArmIntrinsic::SplitArg0 | ArmIntrinsic::HalfWidth | ArmIntrinsic::RequireFp16 | ArmIntrinsic::SveUnavailable},

    // On arm32, we only have half-width versions of these.
    {"vpmaxs", nullptr, Int(8, 8), "pairwise_max", {Int(8, 16)}, ArmIntrinsic::SplitArg0},
    {"vpmaxu", nullptr, UInt(8, 8), "pairwise_max", {UInt(8, 16)}, ArmIntrinsic::SplitArg0},
    {"vpmaxs", nullptr, Int(16, 4), "pairwise_max", {Int(16, 8)}, ArmIntrinsic::SplitArg0},
    {"vpmaxu", nullptr, UInt(16, 4), "pairwise_max", {UInt(16, 8)}, ArmIntrinsic::SplitArg0},
    {"vpmaxs", nullptr, Int(32, 2), "pairwise_max", {Int(32, 4)}, ArmIntrinsic::SplitArg0},
    {"vpmaxu", nullptr, UInt(32, 2), "pairwise_max", {UInt(32, 4)}, ArmIntrinsic::SplitArg0},
    {"vpmaxs", nullptr, Float(32, 2), "pairwise_max", {Float(32, 4)}, ArmIntrinsic::SplitArg0},
    {"vpmaxs", nullptr, Float(16, 4), "pairwise_max", {Float(16, 8)}, ArmIntrinsic::SplitArg0 | ArmIntrinsic::RequireFp16},

    // SMINP, UMINP, FMINP - Pairwise min.
    {nullptr, "sminp", Int(8, 8), "pairwise_min", {Int(8, 16)}, ArmIntrinsic::SplitArg0 | ArmIntrinsic::HalfWidth | ArmIntrinsic::SveUnavailable},
    {nullptr, "uminp", UInt(8, 8), "pairwise_min", {UInt(8, 16)}, ArmIntrinsic::SplitArg0 | ArmIntrinsic::HalfWidth | ArmIntrinsic::SveUnavailable},
    {nullptr, "sminp", Int(16, 4), "pairwise_min", {Int(16, 8)}, ArmIntrinsic::SplitArg0 | ArmIntrinsic::HalfWidth | ArmIntrinsic::SveUnavailable},
    {nullptr, "uminp", UInt(16, 4), "pairwise_min", {UInt(16, 8)}, ArmIntrinsic::SplitArg0 | ArmIntrinsic::HalfWidth | ArmIntrinsic::SveUnavailable},
    {nullptr, "sminp", Int(32, 2), "pairwise_min", {Int(32, 4)}, ArmIntrinsic::SplitArg0 | ArmIntrinsic::HalfWidth | ArmIntrinsic::SveUnavailable},
    {nullptr, "uminp", UInt(32, 2), "pairwise_min", {UInt(32, 4)}, ArmIntrinsic::SplitArg0 | ArmIntrinsic::HalfWidth | ArmIntrinsic::SveUnavailable},
    {nullptr, "fminp", Float(32, 2), "pairwise_min", {Float(32, 4)}, ArmIntrinsic::SplitArg0 | ArmIntrinsic::HalfWidth | ArmIntrinsic::SveUnavailable},
    {nullptr, "fminp", Float(16, 4), "pairwise_min", {Float(16, 8)}, ArmIntrinsic::SplitArg0 | ArmIntrinsic::HalfWidth | ArmIntrinsic::RequireFp16 | ArmIntrinsic::SveUnavailable},

    // On arm32, we only have half-width versions of these.
    {"vpmins", nullptr, Int(8, 8), "pairwise_min", {Int(8, 16)}, ArmIntrinsic::SplitArg0},
    {"vpminu", nullptr, UInt(8, 8), "pairwise_min", {UInt(8, 16)}, ArmIntrinsic::SplitArg0},
    {"vpmins", nullptr, Int(16, 4), "pairwise_min", {Int(16, 8)}, ArmIntrinsic::SplitArg0},
    {"vpminu", nullptr, UInt(16, 4), "pairwise_min", {UInt(16, 8)}, ArmIntrinsic::SplitArg0},
    {"vpmins", nullptr, Int(32, 2), "pairwise_min", {Int(32, 4)}, ArmIntrinsic::SplitArg0},
    {"vpminu", nullptr, UInt(32, 2), "pairwise_min", {UInt(32, 4)}, ArmIntrinsic::SplitArg0},
    {"vpmins", nullptr, Float(32, 2), "pairwise_min", {Float(32, 4)}, ArmIntrinsic::SplitArg0},
    {"vpmins", nullptr, Float(16, 4), "pairwise_min", {Float(16, 8)}, ArmIntrinsic::SplitArg0 | ArmIntrinsic::RequireFp16},

    // SDOT, UDOT - Dot products.
    // Mangle this one manually, there aren't that many and it is a special case.
    {nullptr, "sdot.v2i32.v8i8", Int(32, 2), "dot_product", {Int(32, 2), Int(8, 8), Int(8, 8)}, ArmIntrinsic::NoMangle | ArmIntrinsic::SveUnavailable},
    {nullptr, "udot.v2i32.v8i8", Int(32, 2), "dot_product", {Int(32, 2), UInt(8, 8), UInt(8, 8)}, ArmIntrinsic::NoMangle | ArmIntrinsic::SveUnavailable},
    {nullptr, "udot.v2i32.v8i8", UInt(32, 2), "dot_product", {UInt(32, 2), UInt(8, 8), UInt(8, 8)}, ArmIntrinsic::NoMangle | ArmIntrinsic::SveUnavailable},
    {nullptr, "sdot.v4i32.v16i8", Int(32, 4), "dot_product", {Int(32, 4), Int(8, 16), Int(8, 16)}, ArmIntrinsic::NoMangle | ArmIntrinsic::SveUnavailable},
    {nullptr, "udot.v4i32.v16i8", Int(32, 4), "dot_product", {Int(32, 4), UInt(8, 16), UInt(8, 16)}, ArmIntrinsic::NoMangle | ArmIntrinsic::SveUnavailable},
    {nullptr, "udot.v4i32.v16i8", UInt(32, 4), "dot_product", {UInt(32, 4), UInt(8, 16), UInt(8, 16)}, ArmIntrinsic::NoMangle | ArmIntrinsic::SveUnavailable},
    // USDOT - Mixed-sign dot products (FEAT_I8MM). The unsigned operand comes first.
    {nullptr, "usdot.v2i32.v8i8", Int(32, 2), "dot_product", {Int(32, 2), UInt(8, 8), Int(8, 8)}, ArmIntrinsic::NoMangle | ArmIntrinsic::SveUnavailable},
    {nullptr, "usdot.v4i32.v16i8", Int(32, 4), "dot_product", {Int(32, 4), UInt(8, 16), Int(8, 16)}, ArmIntrinsic::NoMangle | ArmIntrinsic::SveUnavailable},

    // 2x2x8 8-bit matrix multiply-accumulate (FEAT_I8MM).
    {nullptr, "smmla.v4i32.v16i8", Int(32, 4), "matmul_2x2x8", {Int(32, 4), Int(8, 16), Int(8, 16)}, ArmIntrinsic::NoMangle | ArmIntrinsic::SveUnavailable},
    {nullptr, "ummla.v4i32.v16i8", Int(32, 4), "matmul_2x2x8", {Int(32, 4), UInt(8, 16), UInt(8, 16)}, ArmIntrinsic::NoMangle | ArmIntrinsic::SveUnavailable},
    {nullptr, "ummla.v4i32.v16i8", UInt(32, 4), "matmul_2x2x8", {UInt(32, 4), UInt(8, 16), UInt(8, 16)}, ArmIntrinsic::NoMangle | ArmIntrinsic::SveUnavailable},
    {nullptr, "usmmla.v4i32.v16i8", Int(32, 4), "matmul_2x2x8", {Int(32, 4), UInt(8, 16), Int(8, 16)}, ArmIntrinsic::NoMangle | ArmIntrinsic::SveUnavailable},
    // SVE versions.
    {nullptr, "sdot.nxv4i32", Int(32, 4), "dot_product", {Int(32, 4), Int(8, 16), Int(8, 16)}, ArmIntrinsic::NoMangle | ArmIntrinsic::SveNoPredicate | ArmIntrinsic::SveRequired},
    {nullptr, "udot.nxv4i32", Int(32, 4), "dot_product", {Int(32, 4), UInt(8, 16), UInt(8, 16)}, ArmIntrinsic::NoMangle | ArmIntrinsic::SveNoPredicate | ArmIntrinsic::SveRequired},
    {nullptr, "udot.nxv4i32", UInt(32, 4), "dot_product", {UInt(32, 4), UInt(8, 16), UInt(8, 16)}, ArmIntrinsic::NoMangle | ArmIntrinsic::SveNoPredicate | ArmIntrinsic::SveRequired},
    {nullptr, "sdot.nxv2i64", Int(64, 2), "dot_product", {Int(64, 2), Int(16, 8), Int(16, 8)}, ArmIntrinsic::NoMangle | ArmIntrinsic::SveNoPredicate | ArmIntrinsic::Neon64Unavailable | ArmIntrinsic::SveRequired},
    {nullptr, "udot.nxv2i64", Int(64, 2), "dot_product", {Int(64, 2), UInt(16, 8), UInt(16, 8)}, ArmIntrinsic::NoMangle | ArmIntrinsic::SveNoPredicate | ArmIntrinsic::Neon64Unavailable | ArmIntrinsic::SveRequired},
    {nullptr, "udot.nxv2i64", UInt(64, 2), "dot_product", {UInt(64, 2), UInt(16, 8), UInt(16, 8)}, ArmIntrinsic::NoMangle | ArmIntrinsic::SveNoPredicate | ArmIntrinsic::Neon64Unavailable | ArmIntrinsic::SveRequired},

    // ABDL - Widening absolute difference
    // The ARM backend folds both signed and unsigned widening casts of absd to a widening_absd, so we need to handle both signed and
    // unsigned input and return types.
    {"vabdl_i8x8", "vabdl_i8x8", Int(16, 8), "widening_absd", {Int(8, 8), Int(8, 8)}, ArmIntrinsic::NoMangle | ArmIntrinsic::NoPrefix | ArmIntrinsic::SveUnavailable},
    {"vabdl_i8x8", "vabdl_i8x8", UInt(16, 8), "widening_absd", {Int(8, 8), Int(8, 8)}, ArmIntrinsic::NoMangle | ArmIntrinsic::NoPrefix | ArmIntrinsic::SveUnavailable},
    {"vabdl_u8x8", "vabdl_u8x8", Int(16, 8), "widening_absd", {UInt(8, 8), UInt(8, 8)}, ArmIntrinsic::NoMangle | ArmIntrinsic::NoPrefix | ArmIntrinsic::SveUnavailable},
    {"vabdl_u8x8", "vabdl_u8x8", UInt(16, 8), "widening_absd", {UInt(8, 8), UInt(8, 8)}, ArmIntrinsic::NoMangle | ArmIntrinsic::NoPrefix | ArmIntrinsic::SveUnavailable},
    {"vabdl_i16x4", "vabdl_i16x4", Int(32, 4), "widening_absd", {Int(16, 4), Int(16, 4)}, ArmIntrinsic::NoMangle | ArmIntrinsic::NoPrefix | ArmIntrinsic::SveUnavailable},
    {"vabdl_i16x4", "vabdl_i16x4", UInt(32, 4), "widening_absd", {Int(16, 4), Int(16, 4)}, ArmIntrinsic::NoMangle | ArmIntrinsic::NoPrefix | ArmIntrinsic::SveUnavailable},
    {"vabdl_u16x4", "vabdl_u16x4", Int(32, 4), "widening_absd", {UInt(16, 4), UInt(16, 4)}, ArmIntrinsic::NoMangle | ArmIntrinsic::NoPrefix | ArmIntrinsic::SveUnavailable},
    {"vabdl_u16x4", "vabdl_u16x4", UInt(32, 4), "widening_absd", {UInt(16, 4), UInt(16, 4)}, ArmIntrinsic::NoMangle | ArmIntrinsic::NoPrefix | ArmIntrinsic::SveUnavailable},
    {"vabdl_i32x2", "vabdl_i32x2", Int(64, 2), "widening_absd", {Int(32, 2), Int(32, 2)}, ArmIntrinsic::NoMangle | ArmIntrinsic::NoPrefix | ArmIntrinsic::SveUnavailable},
    {"vabdl_i32x2", "vabdl_i32x2", UInt(64, 2), "widening_absd", {Int(32, 2), Int(32, 2)}, ArmIntrinsic::NoMangle | ArmIntrinsic::NoPrefix | ArmIntrinsic::SveUnavailable},
    {"vabdl_u32x2", "vabdl_u32x2", Int(64, 2), "widening_absd", {UInt(32, 2), UInt(32, 2)}, ArmIntrinsic::NoMangle | ArmIntrinsic::NoPrefix | ArmIntrinsic::SveUnavailable},
    {"vabdl_u32x2", "vabdl_u32x2", UInt(64, 2), "widening_absd", {UInt(32, 2), UInt(32, 2)}, ArmIntrinsic::NoMangle | ArmIntrinsic::NoPrefix | ArmIntrinsic::SveUnavailable},

    // FMLAL - Fused widening multiply-add
    {nullptr, "fmlal_f32x8", Float(32, 8), "widening_fma", {Float(32, 8), Float(16, 8), Float(16, 8)}, ArmIntrinsic::NoMangle | ArmIntrinsic::NoPrefix | ArmIntrinsic::SveUnavailable | ArmIntrinsic::RequireFp16},
};

// List of fp16 math functions which we can avoid "emulated" equivalent code generation.
// Only possible if the target has ARMFp16 feature.

// These can be vectorized as fp16 SIMD instruction
const std::set<string> float16_native_funcs = {
    "ceil_f16",
    "floor_f16",
    "is_finite_f16",
    "is_inf_f16",
    "is_nan_f16",
    "sqrt_f16",
    "trunc_f16",
};

// These end up with fp32 math function call.
// However, data type conversion of fp16 <-> fp32 is performed natively rather than emulation.
// SIMD instruction is not available, so scalar based instruction is generated.
const std::map<string, string> float16_transcendental_remapping = {
    {"acos_f16", "acos_f32"},
    {"acosh_f16", "acosh_f32"},
    {"asin_f16", "asin_f32"},
    {"asinh_f16", "asinh_f32"},
    {"atan_f16", "atan_f32"},
    {"atan2_f16", "atan2_f32"},
    {"atanh_f16", "atanh_f32"},
    {"cos_f16", "cos_f32"},
    {"cosh_f16", "cosh_f32"},
    {"exp_f16", "exp_f32"},
    {"log_f16", "log_f32"},
    {"pow_f16", "pow_f32"},
    {"sin_f16", "sin_f32"},
    {"sinh_f16", "sinh_f32"},
    {"tan_f16", "tan_f32"},
    {"tanh_f16", "tanh_f32"},
};

llvm::Type *CodeGen_ARM::llvm_type_with_constraint(const Type &t, bool scalars_are_vectors,
                                                   VectorTypeConstraint constraint) {
    return llvm_type_with_constraint(t, scalars_are_vectors, constraint, target_vscale());
}

llvm::Type *CodeGen_ARM::llvm_type_with_constraint(const Type &t, bool scalars_are_vectors,
                                                   VectorTypeConstraint constraint, int vscale) {
    llvm::Type *ret = llvm_type_of(t.element_of());
    if (!t.is_scalar() || scalars_are_vectors) {
        int lanes = t.lanes();
        if (constraint == VectorTypeConstraint::VScale) {
            lanes /= vscale;
        }
        ret = VectorType::get(ret, lanes, constraint == VectorTypeConstraint::VScale);
    }
    return ret;
}

llvm::Function *CodeGen_ARM::define_intrin_wrapper(const std::string &inner_name,
                                                   const Type &ret_type,
                                                   const std::string &mangled_name,
                                                   const std::vector<Type> &arg_types,
                                                   int intrinsic_flags,
                                                   bool sve_intrinsic,
                                                   int vscale) {

    auto to_llvm_type = [&](const Type &t) {
        return llvm_type_with_constraint(t, (intrinsic_flags & ArmIntrinsic::ScalarsAreVectors),
                                         sve_intrinsic ? VectorTypeConstraint::VScale : VectorTypeConstraint::Fixed,
                                         vscale);
    };

    llvm::Type *llvm_ret_type = to_llvm_type(ret_type);
    std::vector<llvm::Type *> llvm_arg_types;
    std::transform(arg_types.begin(), arg_types.end(), std::back_inserter(llvm_arg_types), to_llvm_type);

    const bool add_predicate = sve_intrinsic && !(intrinsic_flags & ArmIntrinsic::SveNoPredicate);
    bool add_inactive_arg = sve_intrinsic && (intrinsic_flags & ArmIntrinsic::SveInactiveArg);
    bool split_arg0 = intrinsic_flags & ArmIntrinsic::SplitArg0;

    if (!(add_inactive_arg || add_predicate || split_arg0)) {
        // No need to wrap
        return get_llvm_intrin(llvm_ret_type, mangled_name, llvm_arg_types);
    }

    std::vector<llvm::Type *> inner_llvm_arg_types;
    std::vector<Value *> inner_args;
    internal_assert(!arg_types.empty());
    const int inner_lanes = split_arg0 ? arg_types[0].lanes() / 2 : arg_types[0].lanes();

    if (add_inactive_arg) {
        // The fallback value has the same type as ret value.
        // We don't use this, so just pad it with 0.
        inner_llvm_arg_types.push_back(llvm_ret_type);

        Value *zero = Constant::getNullValue(llvm_ret_type);
        inner_args.push_back(zero);
    }
    if (add_predicate) {
        llvm::Type *pred_type = to_llvm_type(Int(1, inner_lanes));
        inner_llvm_arg_types.push_back(pred_type);
        // Halide does not have general support for predication so use
        // constant true for all lanes.
        Value *ptrue = Constant::getAllOnesValue(pred_type);
        inner_args.push_back(ptrue);
    }
    if (split_arg0) {
        llvm::Type *split_arg_type = to_llvm_type(arg_types[0].with_lanes(inner_lanes));
        inner_llvm_arg_types.push_back(split_arg_type);
        inner_llvm_arg_types.push_back(split_arg_type);
        internal_assert(arg_types.size() == 1);
    } else {
        // Push back all argument typs which Halide defines
        std::copy(llvm_arg_types.begin(), llvm_arg_types.end(), std::back_inserter(inner_llvm_arg_types));
    }

    llvm::Function *inner = get_llvm_intrin(llvm_ret_type, mangled_name, inner_llvm_arg_types);
    llvm::FunctionType *inner_ty = inner->getFunctionType();

    llvm::FunctionType *wrapper_ty = llvm::FunctionType::get(inner_ty->getReturnType(), llvm_arg_types, false);

    string wrapper_name = inner_name + unique_name("_wrapper");
    llvm::Function *wrapper =
        llvm::Function::Create(wrapper_ty, llvm::GlobalValue::InternalLinkage, wrapper_name, module.get());
    llvm::BasicBlock *block =
        llvm::BasicBlock::Create(module->getContext(), "entry", wrapper);
    IRBuilderBase::InsertPointGuard insert_point_guard(*builder);
    // This code belongs to another function, with no debug info.
    builder->SetCurrentDebugLocation(DebugLoc());
    builder->SetInsertPoint(block);

    if (split_arg0) {
        // Call the real intrinsic.
        internal_assert(!sve_intrinsic)
            << "Cannot handle slice_vector for sve_intrinsic as vscale has not been set at this point\n";
        Value *low = slice_vector(wrapper->getArg(0), 0, inner_lanes);
        Value *high = slice_vector(wrapper->getArg(0), inner_lanes, inner_lanes);
        inner_args.push_back(low);
        inner_args.push_back(high);
        internal_assert(inner_llvm_arg_types.size() == 2);
    } else {
        for (auto *itr = wrapper->arg_begin(); itr != wrapper->arg_end(); ++itr) {
            inner_args.push_back(itr);
        }
    }

    // Call the real intrinsic.
    Value *ret = builder->CreateCall(inner, inner_args);
    builder->CreateRet(ret);

    // Always inline these wrappers.
    wrapper->addFnAttr(llvm::Attribute::AlwaysInline);

    // Available regardless of SME streaming mode
    wrapper->addFnAttr("aarch64_pstate_sm_compatible");

    llvm::verifyFunction(*wrapper);
    return wrapper;
}

void CodeGen_ARM::init_module() {
    CodeGen_CPU::init_module();

    // TODO: https://github.com/halide/Halide/issues/8872
    // if (target.features_any_of({Target::SVE, Target::SVE2})) {
    if (target.has_feature(Target::SVE2)) {
        user_assert(target.vector_bits != 0) << "For SVE/SVE2 support, Target::vector_bits must be set. For generator target strings, add \"vector_bits_<bits>\".\n";
        user_assert((target.vector_bits % 128) == 0) << "For SVE/SVE2 support, Target::vector_bits must be a multiple of 128.\n";
    } else if (target.has_feature(Target::SVE)) {
        user_warning << "Halide does not support SVE for now. Use SVE2 if your target device supports it.\n";
    }
    if (target.has_feature(Target::SME2)) {
        user_assert(target.sme_streaming_vector_bits() != 0)
            << "For SME2 support, exactly one Target::SME_SVL* feature must be set. For generator target strings, add \"sme_svl<bits>\".\n";
    }

    const bool has_neon = !target.has_feature(Target::NoNEON);
    const bool has_sve = target.has_feature(Target::SVE2);
    const bool has_sme = target.has_feature(Target::SME2);
    if (!(has_neon || has_sve || has_sme)) {
        return;
    }

    enum class SIMDFlavors {
        NeonWidthX1,
        NeonWidthX2,
        SVE,
        Streaming,
    };

    std::vector<SIMDFlavors> flavors;
    if (has_neon) {
        flavors.push_back(SIMDFlavors::NeonWidthX1);
        flavors.push_back(SIMDFlavors::NeonWidthX2);
    }
    if (has_sve) {
        flavors.push_back(SIMDFlavors::SVE);
    }
    if (has_sme) {
        flavors.push_back(SIMDFlavors::Streaming);
    }

    for (const ArmIntrinsic &intrin : intrinsic_defs) {
        if ((intrin.flags & ArmIntrinsic::RequireFp16) && !target.has_feature(Target::ARMFp16)) {
            continue;
        }

        // Get the name of the intrinsic with the appropriate prefix.
        const char *intrin_name = nullptr;
        if (target.bits == 32) {
            intrin_name = intrin.arm32;
        } else {
            intrin_name = intrin.arm64;
        }
        if (!intrin_name) {
            continue;
        }

        // This makes up to three passes defining intrinsics for 64-bit,
        // 128-bit, and, if SVE is available, whatever the SVE target width
        // is. Some variants will not result in a definition getting added based
        // on the target and the intrinsic flags. The intrinsic width may be
        // scaled, and one of two opcodes may be selected by different
        // iterations of this loop.
        for (const auto flavor : flavors) {
            // Assuming intrinsics in Streaming can be handled in the same way as SVE
            // except for the vscale value.
            // This could change when we add a SME specific intrin or a SVE intrin which is
            // unavailable in streaming mode.
            const bool is_sve_or_streaming = (flavor == SIMDFlavors::SVE || flavor == SIMDFlavors::Streaming);

            int vscale = 0;
            IntrinsicsMap *intrinsics_map = nullptr;
            switch (flavor) {
            case SIMDFlavors::NeonWidthX1:
            case SIMDFlavors::NeonWidthX2:
                intrinsics_map = &intrinsics_neon;
                break;
            case SIMDFlavors::SVE:
                vscale = target.vector_bits / 128;
                intrinsics_map = &intrinsics_sve2;
                break;
            case SIMDFlavors::Streaming:
                vscale = target.sme_streaming_vector_bits() / 128;
                intrinsics_map = &intrinsics_streaming;
                break;
            default:
                internal_error << "unreachable\n";
                break;
            }

            // Skip intrinsics that are NEON or SVE only depending on whether compiling for SVE.
            if (is_sve_or_streaming) {
                if (intrin.flags & ArmIntrinsic::SveUnavailable) {
                    continue;
                }
            } else {
                if (intrin.flags & ArmIntrinsic::SveRequired) {
                    continue;
                }
            }
            if ((target.bits == 64) &&
                (intrin.flags & ArmIntrinsic::Neon64Unavailable) &&
                !is_sve_or_streaming) {
                continue;
            }
            // Already declared in the x1 pass.
            if ((flavor == SIMDFlavors::NeonWidthX2) &&
                !(intrin.flags & ArmIntrinsic::HalfWidth)) {
                continue;
            }

            const auto full_name = [&]() -> string {
                // LLVM 24 removed the AArch64 NEON integer min/max intrinsics
                // in favor of the generic intrinsics, which also work on older LLVMs.
                if (target.bits == 64 && !is_sve_or_streaming &&
                    (intrin.ret_type.is_int() || intrin.ret_type.is_uint()) &&
                    (string(intrin.name) == "min" || string(intrin.name) == "max")) {
                    return concat_strings("llvm.", intrin_name);
                }
                const bool is_vanilla_intrinsic = starts_with(intrin_name, "llvm.");
                if (!is_vanilla_intrinsic && (intrin.flags & ArmIntrinsic::NoPrefix) == 0) {
                    const char *prefix =
                        target.bits == 32   ? "llvm.arm.neon." :
                        is_sve_or_streaming ? "llvm.aarch64.sve." :
                                              "llvm.aarch64.neon.";
                    return concat_strings(prefix, intrin_name);
                }
                return intrin_name;
            }();

            int width_factor = 1;
            if (!((intrin.ret_type.lanes() <= 1) && (intrin.flags & ArmIntrinsic::NoMangle))) {
                switch (flavor) {
                case SIMDFlavors::NeonWidthX1:
                    width_factor = 1;
                    break;
                case SIMDFlavors::NeonWidthX2:
                    width_factor = 2;
                    break;
                case SIMDFlavors::SVE:
                case SIMDFlavors::Streaming:
                    width_factor = (intrin.flags & ArmIntrinsic::HalfWidth) ? 2 : 1;
                    width_factor *= vscale;
                    break;
                }
            }

            Type ret_type = intrin.ret_type;
            ret_type = ret_type.with_lanes(ret_type.lanes() * width_factor);
            if (!(intrin.flags & ArmIntrinsic::NoMangle)) {
                internal_assert(ret_type.bits() * ret_type.lanes() <= 128 * width_factor)
                    << "Invalid intrinsic `" << full_name << "`: "
                    << ret_type.bits() << " * " << ret_type.lanes()
                    << " > 128 * " << width_factor;
            }
            vector<Type> arg_types;
            arg_types.reserve(4);
            for (const Type &i : intrin.arg_types) {
                if (i.bits() == 0) {
                    break;
                }
                Type arg_type = i;
                arg_type = arg_type.with_lanes(arg_type.lanes() * width_factor);
                arg_types.emplace_back(arg_type);
            }

            // Generate the LLVM mangled name.
            std::stringstream mangled_name_builder;
            mangled_name_builder << full_name;
            if (starts_with(full_name, "llvm.") && (intrin.flags & ArmIntrinsic::NoMangle) == 0) {
                // Append LLVM name mangling for either the return type or the arguments, or both.
                vector<Type> types;
                if (intrin.flags & ArmIntrinsic::MangleArgs && !is_sve_or_streaming) {
                    types = arg_types;
                } else if (intrin.flags & ArmIntrinsic::MangleRetArgs) {
                    types = {ret_type};
                    types.insert(types.end(), arg_types.begin(), arg_types.end());
                } else {
                    types = {ret_type};
                }
                for (const Type &t : types) {
                    std::string llvm_vector_prefix = is_sve_or_streaming ? ".nxv" : ".v";
                    int mangle_lanes = t.lanes() / (is_sve_or_streaming ? vscale : 1);
                    mangled_name_builder << llvm_vector_prefix << mangle_lanes;
                    if (t.is_int() || t.is_uint()) {
                        mangled_name_builder << "i";
                    } else if (t.is_float()) {
                        mangled_name_builder << "f";
                    }
                    mangled_name_builder << t.bits();
                }
            }
            string mangled_name = mangled_name_builder.str();

            llvm::Function *intrin_impl = define_intrin_wrapper(
                intrin.name, ret_type, mangled_name, arg_types,
                intrin.flags, is_sve_or_streaming, vscale);

            function_does_not_access_memory(intrin_impl);
            intrin_impl->addFnAttr(llvm::Attribute::NoUnwind);
            (*intrinsics_map)[intrin.name].emplace_back(ret_type, arg_types, intrin_impl);

            if (intrin.flags & ArmIntrinsic::AllowUnsignedOp1) {
                // Also generate a version of this intrinsic where the second operand is unsigned.
                arg_types[1] = arg_types[1].with_code(halide_type_uint);
                (*intrinsics_map)[intrin.name].emplace_back(ret_type, arg_types, intrin_impl);
            }
        }
    }
}

void CodeGen_ARM::compile_func(const LoweredFunc &f,
                               const string &simple_name,
                               const string &extern_name) {

    LoweredFunc func = f;
    llvm::Function *llvm_func = module->getFunction(extern_name);
    internal_assert(llvm_func);
    bool is_streaming_task = (f.attributes & LoweredFunc::Attribute::SME_STREAMING_TASK) && target.has_feature(Target::SME2);

    if (target.os != Target::IOS && target.os != Target::MacOS) {
        // Substitute in strided loads to get vld2/3/4 emission. We don't do it
        // on Apple silicon, because doing a dense load and then shuffling is
        // actually faster.
        func.body = SubstituteInStridedLoads()(func.body);
    }
    // Look for opportunities to turn a + (b << c) into umlal/smlal
    // and a - (b << c) into umlsl/smlsl.
    func.body = distribute_shifts(func.body, /* multiply_adds */ true);

    // Inspect vector lanes used in this function to determine feasible vscale.
    // TODO: Target::SVE not supported https://github.com/halide/Halide/issues/8872
    feasible_vscale = 0;
    in_streaming = false;
    if (target.features_any_of({Target::SVE2, Target::SME2})) {
        std::set<int> lanes_used;

        mutate_with(func.body, [&](auto *self, const Expr &e) {
            lanes_used.insert(e.type().lanes());
            return self->mutate_base(e);
        });

        if (is_streaming_task) {
            feasible_vscale = check_feasible_vscale(target.sme_streaming_vector_bits(),  // SVL
                                                    lanes_used, "streaming_", simple_name);
        }
        in_streaming = (feasible_vscale > 0) && is_streaming_task;

        if (!in_streaming && target.has_feature(Target::SVE2)) {
            feasible_vscale = check_feasible_vscale(target.vector_bits,  // VL
                                                    lanes_used, "", simple_name);
        }
    }

    if (in_streaming) {
        llvm_func->addFnAttr("aarch64_pstate_sm_body");
        llvm_func->addFnAttr(llvm::Attribute::NoInline);

        // Workaround for https://github.com/halide/Halide/issues/9182
        // TODO: Revisit for a better solution of compiler-rt equivalent
        llvm_func->addFnAttr("no-builtins");
    } else if (f.attributes & (LoweredFunc::Attribute::SME_STREAMING_TASK |
                               LoweredFunc::Attribute::SME_NONSTREAMING_TASK)) {
        // A task can have its own vscale_range, which would be lost if it
        // were inlined into its caller.
        llvm_func->addFnAttr(llvm::Attribute::NoInline);
    }

    if (feasible_vscale > 0) {
        // Add attribute vscale_range
        llvm::Function *llvm_func = module->getFunction(extern_name);
        internal_assert(llvm_func);
        llvm_func->addFnAttr(llvm::Attribute::getWithVScaleRangeArgs(
            module->getContext(), feasible_vscale, feasible_vscale));
    }

    // Select intrinsics map for neon or sve2, depending on vscale
    effective_intrinsics = in_streaming ? &intrinsics_streaming : feasible_vscale > 0 ? &intrinsics_sve2 :
                                                                                        &intrinsics_neon;

    set_effective_vscale(feasible_vscale);

    // Make sure run-time vscale is equal to compile-time vscale.
    // Avoiding the assert on inner functions is both an efficiency and a correctness issue
    // as the assertion code may not compile in all contexts.
    if (f.linkage != LinkageType::Internal && !target.has_feature(Target::NoAsserts)) {
        int effective_vscale = target_vscale();
        if (effective_vscale != 0) {
            internal_assert(!in_streaming) << "Streaming mode in non-internal linkage func is unexpected\n";
            Expr runtime_vscale = Call::make(Int(32), Call::get_runtime_vscale, {}, Call::PureIntrinsic);
            Expr compiletime_vscale = Expr(effective_vscale);
            std::vector<Expr> args{simple_name, runtime_vscale, compiletime_vscale};
            Expr error = Call::make(Int(32), "halide_error_vscale_invalid", args, Call::Extern);
            func.body = Block::make(AssertStmt::make(runtime_vscale == compiletime_vscale, error), func.body);
        }
        if (target.has_feature(Target::SME2)) {
            // We check regardless of streaming mode enabled or not
            // because streaming task is basically internal linkage.
            Expr runtime_vscale = Call::make(Int(32), Call::get_runtime_streaming_vscale, {}, Call::PureIntrinsic);
            Expr compiletime_vscale = Expr(target.sme_streaming_vector_bits() / 128);
            std::vector<Expr> args{simple_name, runtime_vscale, compiletime_vscale};
            Expr error = Call::make(Int(32), "halide_error_streaming_vscale_invalid", args, Call::Extern);
            func.body = Block::make(AssertStmt::make(runtime_vscale == compiletime_vscale, error), func.body);
        }
    }

    CodeGen_CPU::compile_func(func, simple_name, extern_name);
}

int CodeGen_ARM::check_feasible_vscale(int vector_bits,
                                       const std::set<int> &lanes_used,
                                       const std::string &streaming_or_none,
                                       const std::string &simple_name) {
    internal_assert(vector_bits != 0 && (vector_bits % 128) == 0);
    int vscale = vector_bits / 128;
    bool feasible = true;

    for (const auto lanes : lanes_used) {
        if (lanes <= 1) {
            // Accept scalar
            continue;
        }

        // Check what llvm vector type <vscale x N x ty> could be emitted.
        // 1. N must be integer based on LLVM IR spec.
        // 2. N of odd number is excluded for now because LLVM aarch64 backend has some issue.
        if ((lanes % vscale) || (lanes / vscale % 2)) {
            feasible = false;
            break;
        }
    }

    if (!feasible) {
        user_warning << "In " << simple_name
                     << ", Vectorization factor is not suitable of scalable vector with "
                     << streaming_or_none
                     << "vector_bits=" << vector_bits
                     << ". Disabling " << streaming_or_none << "SVE\n";
        return 0;
    }

    return vscale;
}

void CodeGen_ARM::visit(const Cast *op) {
    if (!simd_intrinsics_disabled() && op->type.is_vector()) {
        if (target.bits == 64 && op->type.is_int_or_uint() && op->type.bits() < 32 &&
            op->value.type().element_of() == Float(32) &&
            Call::as_intrinsic(op->value, {Call::round_half_away})) {
            // Narrow through a 32-bit integer so the conversion is one fcvtas.
            value = codegen(Cast::make(op->type, Cast::make(op->type.with_bits(32), op->value)));
            return;
        }

        vector<Expr> matches;
        for (const Pattern &pattern : casts) {
            if (expr_match(pattern.pattern, op, matches)) {
                if (pattern.intrin.find("shift_right_narrow") != string::npos) {
                    // The shift_right_narrow patterns need the shift to be constant in [1, output_bits].
                    auto const_b = as_const_uint(matches[1]);
                    if (!const_b || *const_b == 0 || (int)*const_b > op->type.bits()) {
                        continue;
                    }
                }
                if (target.bits == 32 && pattern.intrin.find("shift_right") != string::npos) {
                    // The 32-bit ARM backend wants right shifts as negative values.
                    matches[1] = simplify(-cast(matches[1].type().with_code(halide_type_int), matches[1]));
                }
                value = call_overloaded_intrin(op->type, pattern.intrin, matches);
                if (value) {
                    return;
                }
            }
        }

        // Catch signed widening of absolute difference.
        // Catch widening of absolute difference
        Type t = op->type;
        if ((t.is_int() || t.is_uint()) &&
            (op->value.type().is_int() || op->value.type().is_uint()) &&
            t.bits() == op->value.type().bits() * 2) {
            if (const Call *absd = Call::as_intrinsic(op->value, {Call::absd})) {
                value = call_overloaded_intrin(t, "widening_absd", absd->args);
                return;
            }
        }
    }

    // LLVM fptoui generates fcvtzs or fcvtzu in inconsistent way
    if (op->value.type().is_float() &&
        op->type.is_int_or_uint() &&
        target_vscale() == 0) {
        if (Value *v = call_overloaded_intrin(op->type, "fp_to_int", {op->value})) {
            value = v;
            return;
        }
    }

    CodeGen_CPU::visit(op);
}

void CodeGen_ARM::visit(const Add *op) {
    struct Pattern {
        Expr pattern;
        const char *intrin;
    };

    if (simd_intrinsics_disabled()) {
        CodeGen_CPU::visit(op);
        return;
    }

    // FMLAL
    if (op->type.is_vector() && op->type.is_float() && op->type.bits() == 32 &&
        target.features_all_of({Target::ARMv84a, Target::ARMFp16})) {
        // Initial value
        Expr a = Variable::make(Float(32, 0), "a");
        // Values
        Expr b = Variable::make(Float(16, 0), "b");
        Expr c = Variable::make(Float(16, 0), "c");

        static const Pattern patterns[] = {
            {a + widening_mul(b, c), "widening_fma"},
            {widening_mul(b, c) + a, "widening_fma"},
        };

        std::map<std::string, Expr> matches;
        for (const Pattern &p : patterns) {
            if (expr_match(p.pattern, op, matches)) {
                value = call_overloaded_intrin(op->type, p.intrin, {matches["a"], matches["b"], matches["c"]});
                if (value) {
                    return;
                }
            }
        }
    }

    // SDOT, UDOT
    if (op->type.is_vector() && target.has_feature(Target::ARMDotProd) && op->type.is_int_or_uint() && op->type.bits() == 32) {
        // Initial values.
        Expr init_i32 = Variable::make(Int(32, 0), "init");
        Expr init_u32 = Variable::make(UInt(32, 0), "init");
        // Values
        Expr a_i8 = Variable::make(Int(8, 0), "a"), b_i8 = Variable::make(Int(8, 0), "b");
        Expr c_i8 = Variable::make(Int(8, 0), "c"), d_i8 = Variable::make(Int(8, 0), "d");
        Expr a_u8 = Variable::make(UInt(8, 0), "a"), b_u8 = Variable::make(UInt(8, 0), "b");
        Expr c_u8 = Variable::make(UInt(8, 0), "c"), d_u8 = Variable::make(UInt(8, 0), "d");
        // Coefficients
        Expr ac_i8 = Variable::make(Int(8, 0), "ac"), bc_i8 = Variable::make(Int(8, 0), "bc");
        Expr cc_i8 = Variable::make(Int(8, 0), "cc"), dc_i8 = Variable::make(Int(8, 0), "dc");
        Expr ac_u8 = Variable::make(UInt(8, 0), "ac"), bc_u8 = Variable::make(UInt(8, 0), "bc");
        Expr cc_u8 = Variable::make(UInt(8, 0), "cc"), dc_u8 = Variable::make(UInt(8, 0), "dc");

        Expr ma_i8 = widening_mul(a_i8, ac_i8);
        Expr mb_i8 = widening_mul(b_i8, bc_i8);
        Expr mc_i8 = widening_mul(c_i8, cc_i8);
        Expr md_i8 = widening_mul(d_i8, dc_i8);

        Expr ma_u8 = widening_mul(a_u8, ac_u8);
        Expr mb_u8 = widening_mul(b_u8, bc_u8);
        Expr mc_u8 = widening_mul(c_u8, cc_u8);
        Expr md_u8 = widening_mul(d_u8, dc_u8);

        static const Pattern patterns[] = {
            // Signed variants.
            {(init_i32 + widening_add(ma_i8, mb_i8)) + widening_add(mc_i8, md_i8), "dot_product"},
            {init_i32 + (widening_add(ma_i8, mb_i8) + widening_add(mc_i8, md_i8)), "dot_product"},
            {widening_add(ma_i8, mb_i8) + widening_add(mc_i8, md_i8), "dot_product"},

            // Unsigned variants.
            {(init_u32 + widening_add(ma_u8, mb_u8)) + widening_add(mc_u8, md_u8), "dot_product"},
            {init_u32 + (widening_add(ma_u8, mb_u8) + widening_add(mc_u8, md_u8)), "dot_product"},
            {widening_add(ma_u8, mb_u8) + widening_add(mc_u8, md_u8), "dot_product"},
        };

        std::map<std::string, Expr> matches;
        for (const Pattern &p : patterns) {
            if (expr_match(p.pattern, op, matches)) {
                Expr init;
                auto it = matches.find("init");
                if (it == matches.end()) {
                    init = make_zero(op->type);
                } else {
                    init = it->second;
                }
                Expr values = Shuffle::make_interleave({matches["a"], matches["b"],
                                                        matches["c"], matches["d"]});
                Expr coeffs = Shuffle::make_interleave({matches["ac"], matches["bc"],
                                                        matches["cc"], matches["dc"]});
                value = call_overloaded_intrin(op->type, p.intrin, {init, values, coeffs});
                if (value) {
                    return;
                }
            }
        }
    }

    CodeGen_CPU::visit(op);
}

void CodeGen_ARM::visit(const Sub *op) {
    if (simd_intrinsics_disabled()) {
        CodeGen_CPU::visit(op);
        return;
    }

    if (op->type.is_vector()) {
        vector<Expr> matches;
        for (const auto &i : negations) {
            if (expr_match(i.pattern, op, matches)) {
                value = call_overloaded_intrin(op->type, i.intrin, matches);
                return;
            }
        }
    }

    // Peep-hole (0 - b) pattern to generate "negate" instruction
    if (is_const_zero(op->a) &&
        (target_vscale() != 0 && op->type.is_vector()) &&
        (op->type.bits() >= 8 && op->type.is_int())) {
        if (Value *v = call_overloaded_intrin(op->type, "negate", {op->b})) {
            value = v;
            return;
        }
    }

    // llvm.neon.neg/fneg intrinsic doesn't seem to exist. Instead,
    // llvm will generate floating point negate instructions if we ask for (-0.0f)-x
    if (is_const_zero(op->a) &&
        op->type.is_float() &&
        (op->type.bits() >= 32 || is_float16_and_has_feature(op->type)) &&
        (op->type.is_vector() || !target.has_feature(Target::Feature::SVE2))) {

        Constant *a;
        if (op->type.bits() == 16) {
            a = ConstantFP::getNegativeZero(f16_t);
        } else if (op->type.bits() == 32) {
            a = ConstantFP::getNegativeZero(f32_t);
        } else if (op->type.bits() == 64) {
            a = ConstantFP::getNegativeZero(f64_t);
        } else {
            a = nullptr;
            internal_error << "Unknown bit width for floating point type: " << op->type << "\n";
        }

        Value *b = codegen(op->b);

        if (op->type.lanes() > 1) {
            a = get_splat(op->type.lanes(), a);
        }
        ScopedFastMath guard(this);
        value = builder->CreateFSub(a, b);
        return;
    }

    CodeGen_CPU::visit(op);
}

void CodeGen_ARM::visit(const Min *op) {
    // Use a 2-wide vector for scalar floats.
    if (!simd_intrinsics_disabled() &&
        ((op->type.is_float() && target_vscale() == 0) ||
         op->type.is_vector())) {
        value = call_overloaded_intrin(op->type, "min", {op->a, op->b});
        if (value) {
            return;
        }
    }

    CodeGen_CPU::visit(op);
}

void CodeGen_ARM::visit(const Max *op) {
    // Use a 2-wide vector for scalar floats.
    if (!simd_intrinsics_disabled() &&
        ((op->type.is_float() && target_vscale() == 0) ||
         op->type.is_vector())) {
        value = call_overloaded_intrin(op->type, "max", {op->a, op->b});
        if (value) {
            return;
        }
    }

    CodeGen_CPU::visit(op);
}

void CodeGen_ARM::visit(const Store *op) {
    // Predicated store
    const bool is_predicated_store = !is_const_one(op->predicate);
    if (is_predicated_store && target_vscale() == 0) {
        CodeGen_CPU::visit(op);
        return;
    }

    if (simd_intrinsics_disabled()) {
        CodeGen_CPU::visit(op);
        return;
    }

    // A dense store of an interleaving can be done using a vst2 intrinsic
    const Ramp *ramp = op->index.as<Ramp>();

    // We only deal with ramps here except for SVE2
    if (!ramp && target_vscale() == 0) {
        CodeGen_CPU::visit(op);
        return;
    }

    // First dig through let expressions
    vector<pair<string, Expr>> lets;
    Expr rhs = peel_lets(op->value, &lets);
    const Shuffle *shuffle = rhs.as<Shuffle>();

    // Storing each lane of a vector repeated k times is a store of an
    // interleaving of k copies of that vector. On AArch64, for k == 4 and
    // narrow types a single tbl per output vector is cheaper than st4.
    if (auto factor = shuffle ? shuffle->is_repeat_each_lane() : std::nullopt) {
        const int k = *factor;
        if (k <= 3 || (k == 4 && (target.bits == 32 || shuffle->type.bits() >= 32))) {
            rhs = Shuffle::make_interleave(vector<Expr>(k, shuffle->vectors[0]));
            shuffle = rhs.as<Shuffle>();
        }
    }

    // Interleaving store instructions only exist for certain types.
    bool type_ok_for_vst = false;
    Type intrin_type = Handle();
    if (shuffle) {
        Type t = shuffle->vectors[0].type();
        intrin_type = t;
        Type elt = t.element_of();
        int vec_bits = t.bits() * t.lanes();
        if (t.bits() <= target.bits &&
            (elt == Float(32) || elt == Float(64) ||
             is_float16_and_has_feature(elt) ||
             elt == Int(8) || elt == Int(16) || elt == Int(32) || elt == Int(64) ||
             elt == UInt(8) || elt == UInt(16) || elt == UInt(32) || elt == UInt(64))) {
            if (vec_bits % 128 == 0 || target_vscale() > 0) {
                type_ok_for_vst = true;
                intrin_type = intrin_type.with_lanes(native_vector_bits() / t.bits());
            } else if (vec_bits % 64 == 0) {
                type_ok_for_vst = true;
                intrin_type = intrin_type.with_lanes(64 / t.bits());
            }
        }
    }

    if (ramp && is_const_one(ramp->stride) &&
        shuffle && shuffle->is_interleave() &&
        type_ok_for_vst &&
        2 <= shuffle->vectors.size() && shuffle->vectors.size() <= 4) {

        const int num_vecs = shuffle->vectors.size();
        vector<Value *> args(num_vecs);

        Type t = shuffle->vectors[0].type();

        // Assume element-aligned.
        int alignment = t.bytes();

        // Codegen the lets
        for (auto &let : lets) {
            sym_push(let.first, codegen(let.second));
        }

        // Codegen all the vector args.
        for (int i = 0; i < num_vecs; ++i) {
            args[i] = codegen(shuffle->vectors[i]);
        }

        bool is_sve = (target_vscale() > 0);

        // Declare the function
        std::ostringstream instr;
        vector<llvm::Type *> arg_types;
        llvm::Type *intrin_llvm_type = llvm_type_with_constraint(intrin_type, false, is_sve ? VectorTypeConstraint::VScale : VectorTypeConstraint::Fixed);
        if (target.bits == 32) {
            instr << "llvm.arm.neon.vst"
                  << num_vecs
                  << ".p0"
                  << ".v"
                  << intrin_type.lanes()
                  << (t.is_float() ? 'f' : 'i')
                  << t.bits();
            arg_types = vector<llvm::Type *>(num_vecs + 2, intrin_llvm_type);
            arg_types.front() = ptr_t;
            arg_types.back() = i32_t;
        } else {
            if (is_sve) {
                instr << "llvm.aarch64.sve.st"
                      << num_vecs
                      << ".nxv"
                      << (intrin_type.lanes() / target_vscale())
                      << (t.is_float() ? 'f' : 'i')
                      << t.bits();
#if LLVM_VERSION >= 230
                instr << ".p0";
#endif
                arg_types = vector<llvm::Type *>(num_vecs, intrin_llvm_type);
                arg_types.emplace_back(get_vector_type(i1_t, intrin_type.lanes() / target_vscale(), VectorTypeConstraint::VScale));  // predicate
                arg_types.emplace_back(ptr_t);
            } else {
                instr << "llvm.aarch64.neon.st"
                      << num_vecs
                      << ".v"
                      << intrin_type.lanes()
                      << (t.is_float() ? 'f' : 'i')
                      << t.bits()
                      << ".p0";
                arg_types = vector<llvm::Type *>(num_vecs + 1, intrin_llvm_type);
                arg_types.back() = ptr_t;
            }
        }
        llvm::FunctionType *fn_type = FunctionType::get(llvm::Type::getVoidTy(*context), arg_types, false);
        llvm::FunctionCallee fn = module->getOrInsertFunction(instr.str(), fn_type);
        internal_assert(fn);

        // Scalable vector supports predication for smaller than whole vector size.
        internal_assert(target_vscale() > 0 || (t.lanes() >= intrin_type.lanes()));

        Value *vpred_predicated_store_val = nullptr;
        vector<pair<string, Expr>> lets_pred;
        if (is_sve && is_predicated_store) {
            // Note the predicate asked by Store op is set as interleaved vectors,
            // but what we want is the original one,
            // so we need to either deinterleave or get the vector from the input of Shuffle.
            // And we make sure the deinterleaved predicates are all the same.

            // Dig through let expressions
            Expr rhs = peel_lets(op->predicate, &lets_pred);

            Expr vpred_predicated_store;
            bool predicates_are_same = true;
            const Shuffle *shuffle = rhs.as<Shuffle>();
            if (shuffle && shuffle->is_interleave() && shuffle->vectors.size() == static_cast<size_t>(num_vecs)) {
                vpred_predicated_store = shuffle->vectors[0];
                for (int i = 1; i < num_vecs; ++i) {
                    predicates_are_same &= can_prove(vpred_predicated_store == shuffle->vectors[i]);
                }
            } else {
                vpred_predicated_store = Shuffle::make_slice(op->predicate, 0, num_vecs, t.lanes());
                for (int i = 1; i < num_vecs; ++i) {
                    predicates_are_same &= can_prove(vpred_predicated_store == Shuffle::make_slice(op->predicate, i, num_vecs, t.lanes()));
                }
            }

            if (predicates_are_same) {
                // Codegen the lets
                for (auto &let : lets_pred) {
                    sym_push(let.first, codegen(let.second));
                }
                vpred_predicated_store_val = codegen(vpred_predicated_store);
            } else {
                CodeGen_CPU::visit(op);
                return;
            }
        }

        for (int i = 0; i < t.lanes(); i += intrin_type.lanes()) {
            Expr slice_base = simplify(ramp->base + i * num_vecs);
            Expr slice_ramp = Ramp::make(slice_base, ramp->stride, intrin_type.lanes() * num_vecs);
            Value *ptr = codegen_buffer_pointer(op->name, shuffle->vectors[0].type().element_of(), slice_base);

            vector<Value *> slice_args = args;
            // Take a slice of each arg
            for (int j = 0; j < num_vecs; j++) {
                slice_args[j] = slice_vector(slice_args[j], i, intrin_type.lanes());
                slice_args[j] = convert_fixed_or_scalable_vector_type(slice_args[j], get_vector_type(slice_args[j]->getType()->getScalarType(), intrin_type.lanes()));
            }

            if (target.bits == 32) {
                // Set the pointer argument
                slice_args.insert(slice_args.begin(), ptr);
                // Set the alignment argument
                slice_args.push_back(ConstantInt::get(i32_t, alignment));
            } else {
                if (is_sve) {
                    // Set the predicate argument
                    // Use predicate to deactivate tail if t.lanes() is not the multiple of intrin_type.lanes()
                    auto active_lanes = std::min(t.lanes() - i, intrin_type.lanes());
                    auto inactive_lanes = intrin_type.lanes() - active_lanes;
                    Value *vpred;
                    if (is_predicated_store) {
                        vpred = slice_vector(vpred_predicated_store_val, i, active_lanes);
                        if (inactive_lanes > 0) {
                            Value *tail = codegen(const_false(inactive_lanes));
                            vpred = concat_vectors({vpred, tail});
                        }
                    } else {
                        vpred = codegen(make_vector_predicate_1s_0s(active_lanes, inactive_lanes));
                    }

                    slice_args.push_back(vpred);
                }
                // Set the pointer argument
                slice_args.push_back(ptr);
            }

            if (is_sve) {
                for (auto &arg : slice_args) {
                    if (arg->getType()->isVectorTy()) {
                        arg = match_vector_type_scalable(arg, VectorTypeConstraint::VScale);
                    }
                }
            }

            CallInst *store = builder->CreateCall(fn, slice_args);
            add_tbaa_metadata(store, op->name, slice_ramp);
        }

        // pop the lets from the symbol table
        for (auto &let : lets) {
            sym_pop(let.first);
        }
        for (auto &let : lets_pred) {
            sym_pop(let.first);
        }

        return;
    }

    if (target_vscale() > 0) {
        const IntImm *stride = ramp ? ramp->stride.as<IntImm>() : nullptr;
        if (stride && stride->value == 1) {
            CodeGen_CPU::visit(op);
            return;
        } else if (op->index.type().is_vector()) {
            // Scatter
            if (in_streaming) {
                CodeGen_CPU::visit(op);
                return;
            }

            Type elt = op->value.type().element_of();

            // Rewrite float16 case into reinterpret and Store in uint16, as it is unsupported in LLVM
            if (is_float16_and_has_feature(elt)) {
                Type u16_type = op->value.type().with_code(halide_type_uint);
                Expr v = reinterpret(u16_type, op->value);
                codegen(op->with(v, op->index, op->predicate, op->alignment));
                return;
            }

            const int store_lanes = op->value.type().lanes();
            const int index_bits = 32;
            Type type_with_max_bits = Int(std::max(elt.bits(), index_bits));
            // The number of lanes is constrained by index vector type
            const int natural_lanes = natural_vector_size(type_with_max_bits);
            const int vscale_natural_lanes = natural_lanes / target_vscale();

            Expr base = 0;
            Value *elt_ptr = codegen_buffer_pointer(op->name, elt, base);
            Value *val = codegen(op->value);
            Value *index = codegen(op->index);
            Value *store_pred_val = codegen(op->predicate);

            llvm::Type *slice_type = get_vector_type(llvm_type_of(elt), vscale_natural_lanes, VectorTypeConstraint::VScale);
            llvm::Type *slice_index_type = get_vector_type(llvm_type_of(op->index.type().element_of()), vscale_natural_lanes, VectorTypeConstraint::VScale);
            llvm::Type *pred_type = get_vector_type(llvm_type_of(op->predicate.type().element_of()), vscale_natural_lanes, VectorTypeConstraint::VScale);

            std::ostringstream instr;
            instr << "llvm.aarch64.sve.st1.scatter.uxtw."
                  << (elt.bits() != 8 ? "index." : "")  // index is scaled into bytes
                  << "nxv"
                  << vscale_natural_lanes
                  << (elt == Float(32) || elt == Float(64) ? 'f' : 'i')
                  << elt.bits();
#if LLVM_VERSION >= 230
            instr << ".p0";
#endif
            vector<llvm::Type *> arg_types{slice_type, pred_type, elt_ptr->getType(), slice_index_type};
            llvm::FunctionType *fn_type = FunctionType::get(void_t, arg_types, false);
            FunctionCallee fn = module->getOrInsertFunction(instr.str(), fn_type);

            // We need to slice the result into native vector lanes to use intrinsic
            for (int i = 0; i < store_lanes; i += natural_lanes) {
                Value *slice_value = slice_vector(val, i, natural_lanes);
                Value *slice_index = slice_vector(index, i, natural_lanes);
                const int active_lanes = std::min(store_lanes - i, natural_lanes);

                Expr vpred = make_vector_predicate_1s_0s(active_lanes, natural_lanes - active_lanes);
                Value *vpred_val = codegen(vpred);
                vpred_val = convert_fixed_or_scalable_vector_type(vpred_val, pred_type);
                if (is_predicated_store) {
                    Value *sliced_store_vpred_val = slice_vector(store_pred_val, i, natural_lanes);
                    sliced_store_vpred_val = convert_fixed_or_scalable_vector_type(sliced_store_vpred_val, pred_type);
                    vpred_val = builder->CreateAnd(vpred_val, sliced_store_vpred_val);
                }

                slice_value = match_vector_type_scalable(slice_value, VectorTypeConstraint::VScale);
                vpred_val = match_vector_type_scalable(vpred_val, VectorTypeConstraint::VScale);
                slice_index = match_vector_type_scalable(slice_index, VectorTypeConstraint::VScale);
                CallInst *store = builder->CreateCall(fn, {slice_value, vpred_val, elt_ptr, slice_index});
                add_tbaa_metadata(store, op->name, op->index);
            }

            return;
        }
    }

    // If the stride is one or minus one, we can deal with that using vanilla codegen
    const IntImm *stride = ramp ? ramp->stride.as<IntImm>() : nullptr;
    if (stride && (stride->value == 1 || stride->value == -1)) {
        CodeGen_CPU::visit(op);
        return;
    }

    // We have builtins for strided stores with fixed but unknown stride, but they use inline assembly
    if (target.bits != 64 /* Not yet implemented for aarch64 */) {
        ostringstream builtin;
        builtin << "strided_store_"
                << (op->value.type().is_float() ? "f" : "i")
                << op->value.type().bits()
                << "x" << op->value.type().lanes();

        llvm::Function *fn = module->getFunction(builtin.str());
        if (fn) {
            Value *base = codegen_buffer_pointer(op->name, op->value.type().element_of(), ramp->base);
            Value *stride = codegen(ramp->stride * op->value.type().bytes());
            Value *val = codegen(op->value);
            debug(4) << "Creating call to " << builtin.str() << "\n";
            Value *store_args[] = {base, stride, val};
            Instruction *store = builder->CreateCall(fn, store_args);
            (void)store;
            add_tbaa_metadata(store, op->name, op->index);
            return;
        }
    }

    CodeGen_CPU::visit(op);
}

void CodeGen_ARM::visit(const Load *op) {
    // Predicated load
    const bool is_predicated_load = !is_const_one(op->predicate);
    if (is_predicated_load && target_vscale() == 0) {
        CodeGen_CPU::visit(op);
        return;
    }

    if (simd_intrinsics_disabled()) {
        CodeGen_CPU::visit(op);
        return;
    }

    const Ramp *ramp = op->index.as<Ramp>();

    // We only deal with ramps here
    if (!ramp && target_vscale() == 0) {
        CodeGen_CPU::visit(op);
        return;
    }

    // If the stride is in [-1, 1], we can deal with that using vanilla codegen
    const IntImm *stride = ramp ? ramp->stride.as<IntImm>() : nullptr;
    if (stride && (-1 <= stride->value && stride->value <= 1) &&
        target_vscale() == 0) {
        CodeGen_CPU::visit(op);
        return;
    }

    // We have builtins for strided loads with fixed but unknown stride, but they use inline assembly.
    if (target.bits != 64 /* Not yet implemented for aarch64 */) {
        ostringstream builtin;
        builtin << "strided_load_"
                << (op->type.is_float() ? "f" : "i")
                << op->type.bits()
                << "x" << op->type.lanes();

        llvm::Function *fn = module->getFunction(builtin.str());
        if (fn) {
            Value *base = codegen_buffer_pointer(op->name, op->type.element_of(), ramp->base);
            Value *stride = codegen(ramp->stride * op->type.bytes());
            debug(4) << "Creating call to " << builtin.str() << "\n";
            Value *args[] = {base, stride};
            Instruction *load = builder->CreateCall(fn, args, builtin.str());
            add_tbaa_metadata(load, op->name, op->index);
            value = load;
            return;
        }
    }

    if ((target_vscale() > 0)) {
        if (stride && stride->value <= 1) {
            CodeGen_CPU::visit(op);
            return;
        } else if (op->index.type().is_vector()) {
            // General Gather Load
            if (in_streaming) {
                CodeGen_CPU::visit(op);
                return;
            }

            // Rewrite float16 case into load in uint16 and reinterpret, as it is unsupported in LLVM
            if (is_float16_and_has_feature(op->type)) {
                Type u16_type = op->type.with_code(halide_type_uint);
                Expr equiv = Load::make(u16_type, op->name, op->index, op->image, op->param, op->predicate, op->alignment, op->is_streaming);
                equiv = reinterpret(op->type, equiv);
                equiv = common_subexpression_elimination(equiv);
                value = codegen(equiv);
                return;
            }

            Type elt = op->type.element_of();
            const int load_lanes = op->type.lanes();
            const int index_bits = 32;
            Type type_with_max_bits = Int(std::max(elt.bits(), index_bits));
            // The number of lanes is constrained by index vector type
            const int natural_lanes = natural_vector_size(type_with_max_bits);
            const int vscale_natural_lanes = natural_lanes / target_vscale();

            Expr base = 0;
            Value *elt_ptr = codegen_buffer_pointer(op->name, elt, base);
            Value *index = codegen(op->index);
            Value *load_pred_val = codegen(op->predicate);

            llvm::Type *slice_type = get_vector_type(llvm_type_of(elt), vscale_natural_lanes, VectorTypeConstraint::VScale);
            llvm::Type *slice_index_type = get_vector_type(llvm_type_of(op->index.type().element_of()), vscale_natural_lanes, VectorTypeConstraint::VScale);
            llvm::Type *pred_type = get_vector_type(llvm_type_of(op->predicate.type().element_of()), vscale_natural_lanes, VectorTypeConstraint::VScale);

            std::ostringstream instr;
            instr << "llvm.aarch64.sve.ld1.gather.uxtw."
                  << (elt.bits() != 8 ? "index." : "")  // index is scaled into bytes
                  << "nxv"
                  << vscale_natural_lanes
                  << (elt == Float(32) || elt == Float(64) ? 'f' : 'i')
                  << elt.bits();
#if LLVM_VERSION >= 230
            instr << ".p0";
#endif

            llvm::FunctionType *fn_type = FunctionType::get(slice_type, {pred_type, elt_ptr->getType(), slice_index_type}, false);
            FunctionCallee fn = module->getOrInsertFunction(instr.str(), fn_type);

            // We need to slice the result in to native vector lanes to use intrinsic
            vector<Value *> results;
            for (int i = 0; i < load_lanes; i += natural_lanes) {
                Value *slice_index = slice_vector(index, i, natural_lanes);

                const int active_lanes = std::min(load_lanes - i, natural_lanes);

                Expr vpred = make_vector_predicate_1s_0s(active_lanes, natural_lanes - active_lanes);
                Value *vpred_val = codegen(vpred);
                if (is_predicated_load) {
                    Value *sliced_load_vpred_val = slice_vector(load_pred_val, i, natural_lanes);
                    sliced_load_vpred_val = convert_fixed_or_scalable_vector_type(sliced_load_vpred_val, vpred_val->getType());
                    vpred_val = builder->CreateAnd(vpred_val, sliced_load_vpred_val);
                }

                vpred_val = match_vector_type_scalable(vpred_val, VectorTypeConstraint::VScale);
                slice_index = match_vector_type_scalable(slice_index, VectorTypeConstraint::VScale);
                CallInst *gather = builder->CreateCall(fn, {vpred_val, elt_ptr, slice_index});
                add_tbaa_metadata(gather, op->name, op->index);
                results.push_back(gather);
            }

            // Retrieve original lanes
            value = concat_vectors(results);
            value = slice_vector(value, 0, load_lanes);
            return;
        }
    }

    CodeGen_CPU::visit(op);
}

void CodeGen_ARM::visit(const Shuffle *op) {
    // For small strided loads on non-Apple hardware, we may want to use vld2,
    // vld3, vld4, etc. These show up in the IR as slice shuffles of wide dense
    // loads. LLVM expects the same. The base codegen class breaks the loads
    // into native vectors, which triggers shuffle instructions rather than
    // vld2, vld3, vld4. So here we explicitly do the load as a single big dense
    // load.
    auto slice = op->is_slice();
    const int stride = slice ? slice->stride : 0;
    const Load *load = op->vectors[0].as<Load>();
    if (target.os != Target::IOS && target.os != Target::MacOS &&
        load &&
        op->vectors.size() == 1 &&
        slice &&
        2 <= stride && stride <= 4 &&
        slice->begin < stride &&
        load->type.lanes() == stride * op->type.lanes()) {

#if LLVM_VERSION >= 240
        // LLVM 24 folds slices into deinterleave shuffles, obscuring the
        // interleaved-load pattern, and removed InterleavedAccessPass lowering
        // of multi-vector SVE deinterleave intrinsics (whose post-legalize DAG
        // combine fails to match consecutive loads under vscale_range). Load
        // one native-width result at a time.
        const Ramp *ramp = load->index.as<Ramp>();
        internal_assert(ramp && is_const_one(ramp->stride));
        const int native_lanes = native_vector_bits() / op->type.bits();
        vector<Value *> slices;
        for (int i = 0; i < op->type.lanes(); i += native_lanes) {
            const int slice_lanes = std::min(native_lanes, op->type.lanes() - i);
            const int offset = i * stride;
            Expr slice_index = Ramp::make(simplify(ramp->base + offset), ramp->stride, slice_lanes * stride);
            Expr slice_predicate = Shuffle::make_slice({load->predicate}, offset, 1, slice_lanes * stride);
            Expr slice_load = load->with(slice_index, slice_predicate, load->alignment + offset);
            Value *loaded = codegen_dense_vector_load(slice_load.as<Load>(), nullptr, /* slice_to_native */ false);
            vector<int> indices(slice_lanes);
            for (int j = 0; j < slice_lanes; j++) {
                indices[j] = slice->begin + j * stride;
            }
            slices.push_back(CodeGen_CPU::shuffle_vectors(loaded, indices));
        }
        value = concat_vectors(slices);
#else
        value = codegen_dense_vector_load(load, nullptr, /* slice_to_native */ false);
        value = CodeGen_CPU::shuffle_vectors(value, op->indices);
#endif
        return;
    }

    if (target_vscale() == 0) {
        CodeGen_CPU::visit(op);
        return;
    }

    const int total_lanes = op->type.lanes();
    if (op->type.bits() == 1) {
        // Peep-hole pattern that matches SVE "whilelt" which represents particular pattern of
        // vector predicate. e.g. 11100000 (active_lanes=3, all_lanes=8)
        if (op->is_concat() && op->vectors.size() == 2 &&
            op->type.is_int_or_uint() &&
            is_power_of_two(total_lanes) &&
            total_lanes >= 2 * target_vscale() && total_lanes <= 16 * target_vscale() &&
            is_const_one(op->vectors[0]) && is_const_zero(op->vectors[1])) {

            int active_lanes = op->vectors[0].type().lanes();
            value = codegen_whilelt(op->type.lanes(), 0, active_lanes);
            return;
        } else {
            // Rewrite to process 1bit type vector as 8 bit vector, and then cast back
            std::vector<Expr> vecs_i8;
            vecs_i8.reserve(op->vectors.size());
            for (const auto &vec_i1 : op->vectors) {
                Type upgraded_type = vec_i1.type().with_bits(8);
                vecs_i8.emplace_back(Cast::make(upgraded_type, vec_i1));
            }
            Expr equiv = Shuffle::make(vecs_i8, op->indices);
            equiv = Cast::make(op->type, equiv);
            equiv = common_subexpression_elimination(equiv);
            value = codegen(equiv);
            return;
        }
    } else if (op->is_concat() && op->vectors.size() == 2) {
        // Here, we deal with some specific patterns of concat(a, b).
        // Others are decomposed by CodeGen_LLVM at first,
        // which in turn calls CodeGen_ARM::concat_vectors().

        if (const Broadcast *bc_1 = op->vectors[1].as<Broadcast>()) {
            // Common pattern where padding is appended to align lanes.
            // Create broadcast of padding with dst lanes, then insert vec[0] at lane 0.
            Value *val_0 = codegen(op->vectors[0]);
            Value *val_1_scalar = codegen(bc_1->value);
            Value *padding = builder->CreateVectorSplat(llvm::ElementCount::getScalable(total_lanes / target_vscale()), val_1_scalar);
            value = insert_scalable_vector(padding, val_0, 0);
            return;
        }
    }

    CodeGen_CPU::visit(op);
}

llvm::Type *CodeGen_ARM::get_vector_type_from_value(Value *vec_or_scalar, int n) {
    llvm::Type *t = vec_or_scalar->getType();
    llvm::Type *elt = t->isVectorTy() ? get_vector_element_type(t) : t;
    return CodeGen_CPU::get_vector_type(elt, n);
}

Value *CodeGen_ARM::concat_vectors(const vector<Value *> &vecs) {
    // Override only for scalable vector which includes
    // the case where scalars are concatenated into scalable vector.
    if (target_vscale() == 0 ||
        vecs.size() <= 1 ||
        isa<FixedVectorType>(vecs[0]->getType())) {
        return CodeGen_CPU::concat_vectors(vecs);
    }

    int total_lanes = 0;
    for (auto *v : vecs) {
        total_lanes += get_vector_num_elements(v->getType());
    }

    llvm::Type *concat_type = get_vector_type(get_vector_element_type(vecs[0]->getType()), total_lanes);
    Value *ret = UndefValue::get(concat_type);
    int insert_index = 0;
    for (auto *v : vecs) {
        ret = insert_scalable_vector(ret, v, insert_index);
        insert_index += get_vector_num_elements(v->getType());
    }
    return ret;
}

Value *CodeGen_ARM::slice_vector(llvm::Value *vec, int start, int slice_size) {
    // Override only for scalable vector
    if (target_vscale() == 0 ||
        !is_scalable_vector(vec)) {
        return CodeGen_CPU::slice_vector(vec, start, slice_size);
    }

    const int vec_lanes = get_vector_num_elements(vec->getType());
    if (slice_size == 1) {
        return builder->CreateExtractElement(vec, ConstantInt::get(i64_t, start, true));
    } else if (start == 0) {
        if (vec_lanes == slice_size) {
            return vec;
        } else if (vec_lanes < slice_size) {
            return insert_scalable_vector(UndefValue::get(get_vector_type_from_value(vec, slice_size)), vec, 0);
        } else {
            auto *dst_type = get_vector_type_from_value(vec, slice_size);
            Value *val_index = ConstantInt::get(i64_t, 0, true);
            return builder->CreateExtractVector(dst_type, vec, val_index);
        }
    } else {
        const int extract_size = std::min(vec_lanes - start, slice_size);
        Value *extracted = extract_scalable_vector(vec, start, extract_size);
        if (slice_size == extract_size) {
            return extracted;
        } else {
            Value *sliced = UndefValue::get(get_vector_type_from_value(vec, slice_size));
            sliced = insert_scalable_vector(sliced, extracted, 0);
            return sliced;
        }
    }
}

Value *CodeGen_ARM::create_undef_vector_like(Value *ref_vec, int lanes) {
    llvm::Type *elt = get_vector_element_type(ref_vec->getType());
    return PoisonValue::get(get_vector_type(elt, lanes));
}

Value *CodeGen_ARM::extract_scalable_vector(Value *vec, int start, int extract_size) {
    internal_assert(target_vscale() > 0 && is_scalable_vector(vec));
    internal_assert(start + extract_size <= get_vector_num_elements(vec->getType()));  // No overrun

    if (extract_size == 1) {
        return builder->CreateExtractElement(vec, ConstantInt::get(i64_t, start, true));
    } else {
        // To follow the requirement of ‘llvm.vector.extract’ intrinsic that
        // idx must be a constant multiple of the known-minimum vector length of the result type,
        // the extraction is performed as multiple sub-extraction, where the worst case is extraction of scalar.
        std::vector<Value *> sub_slices;
        int i = 0;
        while (i < extract_size) {
            int sub_extract_pos = start + i;
            for (int sub_extract_size = extract_size - i; sub_extract_size > 0; --sub_extract_size) {
                if (sub_extract_pos % sub_extract_size == 0) {
                    Value *sub_extracted;
                    if (sub_extract_size == 1) {
                        sub_extracted = builder->CreateExtractElement(vec, sub_extract_pos);
                    } else {
                        // In vector operation, index needs to be normalized by vscale
                        internal_assert(sub_extract_pos % target_vscale() == 0);
                        Value *idx_val = ConstantInt::get(i64_t, sub_extract_pos / target_vscale(), true);
                        llvm::Type *sub_extract_type = get_vector_type_from_value(vec, sub_extract_size);
                        sub_extracted = builder->CreateExtractVector(sub_extract_type, vec, idx_val);
                    }
                    sub_slices.push_back(sub_extracted);

                    i += sub_extract_size;
                    break;
                }
            }
        }
        Value *extracted = concat_vectors(sub_slices);
        return extracted;
    }
}

Value *CodeGen_ARM::insert_scalable_vector(Value *base_vec, Value *new_vec, int start) {
    const int base_lanes = get_vector_num_elements(base_vec->getType());
    const int new_vec_lanes = get_vector_num_elements(new_vec->getType());
    llvm::Type *element_type = get_vector_element_type(base_vec->getType());

    internal_assert(start + new_vec_lanes <= base_lanes);

    if (base_lanes == 1 && new_vec_lanes == 1) {
        return new_vec;
    }

    internal_assert(target_vscale() > 0 && is_scalable_vector(base_vec));

    if (!new_vec->getType()->isVectorTy()) {
        return builder->CreateInsertElement(base_vec, new_vec, start);
    } else if (start % new_vec_lanes == 0) {
        // Most of the ordinal use cases are this pattern
        // In vector operation, index needs to be normalized by vscale
        Value *val_start_index = ConstantInt::get(i64_t, start / target_vscale(), true);
        return builder->CreateInsertVector(base_vec->getType(), base_vec, new_vec, val_start_index);
    }

    // To follow the requirement of ‘llvm.vector.insert’ intrinsic that
    // idx must be a constant multiple of subvec’s known minimum vector length,
    // insertion is performed in multiple sub slices.
    Value *ret = base_vec;
    int extract_index = 0;
    int insert_index = start;
    int sub_slice_size = std::min(start, new_vec_lanes);

    while (extract_index < new_vec_lanes) {
        if (extract_index + sub_slice_size <= new_vec_lanes &&  // Condition to not overrun
            extract_index % sub_slice_size == 0 &&              // Requirement of LLVM intrinsic
            insert_index % sub_slice_size == 0) {               // Requirement of LLVM intrinsic

            if (sub_slice_size == 1) {
                Value *sub_slice = builder->CreateExtractElement(new_vec, extract_index);
                ret = builder->CreateInsertElement(ret, sub_slice, insert_index);
            } else {
                // In vector operation, index needs to be normalized by vscale
                internal_assert(extract_index % target_vscale() == 0);
                internal_assert(insert_index % target_vscale() == 0);
                Value *val_extract_index = ConstantInt::get(i64_t, extract_index / target_vscale(), true);
                Value *val_insert_index = ConstantInt::get(i64_t, insert_index / target_vscale(), true);
                llvm::Type *sub_sliced_type = get_vector_type(element_type, sub_slice_size);
                Value *sub_slice = builder->CreateExtractVector(sub_sliced_type, new_vec, val_extract_index);
                ret = builder->CreateInsertVector(base_vec->getType(), ret, sub_slice, val_insert_index);
            }
            insert_index += sub_slice_size;
            extract_index += sub_slice_size;
        } else {
            // move on to next candidate
            --sub_slice_size;
        }
    }
    return ret;
}

Value *CodeGen_ARM::interleave_vectors(const std::vector<Value *> &vecs) {
    if (simd_intrinsics_disabled() || target_vscale() == 0 ||
        vecs.size() < 2 ||
        !is_scalable_vector(vecs[0])) {
        return CodeGen_CPU::interleave_vectors(vecs);
    }

    // Lower into llvm.vector.interleave intrinsic.
    const std::set<int> supported_strides{2, 3, 4, 8};
    const int stride = vecs.size();
    const int src_lanes = get_vector_num_elements(vecs[0]->getType());

    if (supported_strides.find(stride) != supported_strides.end() &&
        is_power_of_two(src_lanes) &&
        src_lanes % target_vscale() == 0 &&
        src_lanes / target_vscale() > 1) {

        llvm::Type *elt = get_vector_element_type(vecs[0]->getType());
        llvm::Type *ret_type = get_vector_type(elt, src_lanes * stride);

        std::string instr = concat_strings("llvm.vector.interleave", stride, mangle_llvm_type(ret_type));

        std::vector<llvm::Type *> arg_types(stride, vecs[0]->getType());
        llvm::FunctionType *fn_type = FunctionType::get(ret_type, arg_types, false);
        FunctionCallee fn = module->getOrInsertFunction(instr, fn_type);

        CallInst *interleave = builder->CreateCall(fn, vecs);
        return interleave;
    }

    return CodeGen_CPU::interleave_vectors(vecs);
};

Value *CodeGen_ARM::shuffle_vectors(Value *a, Value *b, const std::vector<int> &indices) {
    if (simd_intrinsics_disabled() || target_vscale() == 0 ||
        !is_scalable_vector(a)) {
        return CodeGen_CPU::shuffle_vectors(a, b, indices);
    }

    internal_assert(a->getType() == b->getType());
    llvm::Type *src_type = a->getType();
    llvm::Type *elt = get_vector_element_type(src_type);
    const int bits = elt->getScalarSizeInBits();
    // note: lanes are multiplied by vscale
    const int natural_lanes = natural_vector_size(Int(bits));
    const int src_lanes = get_vector_num_elements(src_type);
    const int dst_lanes = indices.size();

    if (src_type->isVectorTy()) {
        // i1 -> shuffle with i8 -> i1
        if (src_type->getScalarSizeInBits() == 1) {
            internal_assert(src_type->isIntegerTy()) << "1 bit floating point type is unexpected\n";
            a = builder->CreateIntCast(a, VectorType::get(i8_t, dyn_cast<llvm::VectorType>(src_type)), false);
            b = builder->CreateIntCast(b, VectorType::get(i8_t, dyn_cast<llvm::VectorType>(src_type)), false);
            Value *v = shuffle_vectors(a, b, indices);
            return builder->CreateIntCast(v, VectorType::get(i1_t, dyn_cast<llvm::VectorType>(v->getType())), false);
        }

        // Check if deinterleaved slice
        {
            // Get the stride of slice
            int slice_stride = 0;
            const int start_index = indices[0];
            if (dst_lanes > 1) {
                const int stride = indices[1] - start_index;
                bool stride_equal = true;
                for (int i = 2; i < dst_lanes; ++i) {
                    stride_equal &= (indices[i] == start_index + i * stride);
                }
                slice_stride = stride_equal ? stride : 0;
            }

            // Lower slice with stride into llvm.vector.deinterleave intrinsic
            const std::set<int> supported_strides{2, 3, 4, 8};
            if (supported_strides.find(slice_stride) != supported_strides.end() &&
                dst_lanes * slice_stride == src_lanes &&
                indices.front() < slice_stride &&  // Start position cannot be larger than stride
                is_power_of_two(dst_lanes) &&
                dst_lanes % target_vscale() == 0 &&
                dst_lanes / target_vscale() > 1) {

                std::string instr = concat_strings("llvm.vector.deinterleave", slice_stride, mangle_llvm_type(a->getType()));

                // We cannot mix FixedVector and ScalableVector, so dst_type must be scalable
                llvm::Type *dst_type = get_vector_type(elt, dst_lanes / target_vscale(), VectorTypeConstraint::VScale);
                StructType *sret_type = StructType::get(*context, std::vector(slice_stride, dst_type));
                std::vector<llvm::Type *> arg_types{a->getType()};
                llvm::FunctionType *fn_type = FunctionType::get(sret_type, arg_types, false);
                FunctionCallee fn = module->getOrInsertFunction(instr, fn_type);

                CallInst *deinterleave = builder->CreateCall(fn, {a});
                // extract one element out of the returned struct
                Value *extracted = builder->CreateExtractValue(deinterleave, indices.front());

                return extracted;
            }
        }
    }

    // Perform vector shuffle by decomposing the operation to multiple native shuffle steps
    // which calls shuffle_scalable_vectors_general() which emits TBL/TBL2 instruction
    DecomposeVectorShuffle shuffler(*this, a, b, get_vector_num_elements(a->getType()), natural_lanes);
    return shuffler.run(indices);
}

Value *CodeGen_ARM::shuffle_scalable_vectors_general(Value *a, Value *b, const std::vector<int> &indices) {
    internal_assert(a) << "Must provide a valid vector operand";
    internal_assert(!indices.empty()) << "Cannot shuffle with empty indices";

    llvm::Type *elt = get_vector_element_type(a->getType());
    const int bits = elt->getScalarSizeInBits();
    const int natural_lanes = natural_vector_size(Int(bits));
    const int src_lanes = get_vector_num_elements(a->getType());
    const int dst_lanes = indices.size();
    llvm::Type *dst_type = get_vector_type(elt, dst_lanes);

    internal_assert(target_vscale() > 0 && is_scalable_vector(a)) << "Only deal with scalable vectors\n";
    internal_assert(src_lanes == natural_lanes && dst_lanes == natural_lanes)
        << "Only deal with vector with natural_lanes\n";

    // We select TBL or TBL2 intrinsic depending on indices range
    int highest_lane = *std::max_element(indices.begin(), indices.end());
    internal_assert(highest_lane >= 0)
        << "highest_lane was "
        << (highest_lane == SliceIndexNone            ? "SliceIndexNone" :
            highest_lane == SliceIndexCarryPrevResult ? "SliceIndexCarryPrevResult" :
                                                        "")
        << " (" << highest_lane << ")";

    bool use_tbl = highest_lane < src_lanes;
    internal_assert(use_tbl || b) << "'b' must be valid in case of tbl2\n";

    auto instr = concat_strings("llvm.aarch64.sve.", use_tbl ? "tbl" : "tbl2", mangle_llvm_type(dst_type));

    Value *val_indices = codegen_shuffle_indices(bits, indices);
    llvm::Type *vt_natural = get_vector_type(elt, natural_lanes);
    std::vector<llvm::Type *> llvm_arg_types;
    std::vector<llvm::Value *> llvm_arg_vals;
    if (use_tbl) {
        llvm_arg_types = {vt_natural, val_indices->getType()};
        llvm_arg_vals = {a, val_indices};
    } else {
        llvm_arg_types = {vt_natural, vt_natural, val_indices->getType()};
        llvm_arg_vals = {a, b, val_indices};
    }
    llvm::FunctionType *fn_type = FunctionType::get(vt_natural, llvm_arg_types, false);
    FunctionCallee fn = module->getOrInsertFunction(instr, fn_type);

    Value *v = builder->CreateCall(fn, llvm_arg_vals);
    return v;
}

Value *CodeGen_ARM::codegen_shuffle_indices(int bits, const std::vector<int> &indices) {
    const int lanes = indices.size();
    llvm::Type *index_type = IntegerType::get(module->getContext(), bits);
    llvm::Type *index_vec_type = get_vector_type(index_type, lanes);

    std::vector<Constant *> llvm_indices(lanes);
    for (int i = 0; i < lanes; i++) {
        int idx = indices[i];
        llvm_indices[i] = idx >= 0 ? ConstantInt::get(index_type, idx) : UndefValue::get(index_type);
    }

    Value *v = ConstantVector::get(llvm_indices);
    v = builder->CreateInsertVector(index_vec_type, UndefValue::get(index_vec_type),
                                    v, ConstantInt::get(i64_t, 0));
    return v;
}

Value *CodeGen_ARM::codegen_whilelt(int total_lanes, int start, int end) {
    // Generates SVE "whilelt" instruction which represents vector predicate pattern of
    // e.g. 11100000 (total_lanes = 8 , start = 0, end = 3)
    //     -> @llvm.aarch64.sve.whilelt.nxv8i1.i32(i32 0, i32 3)
    internal_assert(target_vscale() > 0);
    internal_assert(total_lanes % target_vscale() == 0);
    std::string instr = concat_strings("llvm.aarch64.sve.whilelt.nxv", total_lanes / target_vscale(), "i1.i32");

    llvm::Type *pred_type = get_vector_type(llvm_type_of(Int(1)), total_lanes);
    llvm::FunctionType *fn_type = FunctionType::get(pred_type, {i32_t, i32_t}, false);
    FunctionCallee fn = module->getOrInsertFunction(instr, fn_type);

    value = builder->CreateCall(fn, {ConstantInt::get(i32_t, start), ConstantInt::get(i32_t, end)});
    return value;
}

void CodeGen_ARM::visit(const Ramp *op) {
    if (target_vscale() != 0 && op->type.is_int_or_uint()) {
        if (is_const_zero(op->base) && is_const_one(op->stride)) {
            value = builder->CreateStepVector(llvm_type_of(op->type));
            return;
        } else {
            Expr broadcast_base = Broadcast::make(op->base, op->lanes);
            Expr broadcast_stride = Broadcast::make(op->stride, op->lanes);
            Expr step_ramp = Ramp::make(make_zero(op->base.type()), make_one(op->base.type()), op->lanes);
            value = codegen(broadcast_base + broadcast_stride * step_ramp);
            return;
        }
    }

    CodeGen_CPU::visit(op);
}

void CodeGen_ARM::visit(const Call *op) {
    if (op->is_intrinsic(Call::dynamic_shuffle) &&
        op->type.is_vector() &&
        op->args[0].type().lanes() <= max_dynamic_shuffle_table_size(op->type.element_of(), target)) {
        const int table_lanes = op->args[0].type().lanes();
        // Each table register holds 16 (AArch64) or 8 (ARMv7) bytes.
        const int reg_lanes = target.bits == 64 ? 16 : 8;
        const int regs = (table_lanes + reg_lanes - 1) / reg_lanes;
        // AArch64 tbl can produce 8 or 16 lanes. ARMv7 vtbl produces 8.
        const int slice_lanes = (target.bits == 64 && op->type.lanes() > 8) ? 16 : 8;
        const string intrin = target.bits == 64 ?
                                  "llvm.aarch64.neon.tbl" + std::to_string(regs) + (slice_lanes == 8 ? ".v8i8" : ".v16i8") :
                                  "llvm.arm.neon.vtbl" + std::to_string(regs);
        Value *table = codegen(op->args[0]);
        vector<Value *> tables;
        tables.reserve(regs);
        for (int i = 0; i < regs; i++) {
            tables.push_back(slice_vector(table, i * reg_lanes, reg_lanes));
        }
        value = codegen_dynamic_shuffle(op, slice_lanes, intrin, tables);
        return;
    }

    if (op->is_intrinsic(Call::sorted_avg)) {
        value = codegen(halving_add(op->args[0], op->args[1]));
        return;
    }

    if (op->is_intrinsic(Call::rounding_shift_right)) {
        // LLVM wants these as rounding_shift_left with a negative b instead.
        Expr b = op->args[1];
        if (!b.type().is_int()) {
            b = Cast::make(b.type().with_code(halide_type_int), b);
        }
        value = codegen(rounding_shift_left(op->args[0], simplify(-b)));
        return;
    } else if (op->is_intrinsic(Call::widening_shift_right) && op->args[1].type().is_int()) {
        // We want these as left shifts with a negative b instead.
        value = codegen(widening_shift_left(op->args[0], simplify(-op->args[1])));
        return;
    } else if (op->is_intrinsic(Call::shift_right) && op->args[1].type().is_int()) {
        // We want these as left shifts with a negative b instead.
        value = codegen(op->args[0] << simplify(-op->args[1]));
        return;
    } else if (op->is_intrinsic(Call::fixed_to_float)) {
        // Neon's fixed-point converts (scvtf/ucvtf #k, vcvt.f32.s32 #k) take
        // 32-bit lanes on both arm32 and arm64 and 64-bit lanes on arm64. SVE
        // has no fixed-point form.
        const Expr &x = op->args[0];
        auto k = as_const_uint(op->args[1]);
        const int bits = op->type.bits();
        if (!simd_intrinsics_disabled() && target_vscale() == 0 && op->type.is_vector() && k &&
            x.type().bits() == bits &&
            (bits == 32 || (bits == 64 && target.bits == 64))) {
            const int lanes = (op->type.lanes() * bits <= 64 ? 64 : 128) / bits;
            const std::string name =
                std::string(target.bits == 64 ? "llvm.aarch64" : "llvm.arm") + ".neon.vcvtfx" +
                (x.type().is_int() ? "s" : "u") + "2fp." +
                "v" + std::to_string(lanes) + "f" + std::to_string(bits) + "." +
                "v" + std::to_string(lanes) + "i" + std::to_string(bits);
            llvm::FunctionType *fn_type =
                llvm::FunctionType::get(llvm_type_of(op->type.with_lanes(lanes)),
                                        {llvm_type_of(x.type().with_lanes(lanes)), i32_t}, false);
            llvm::Function *fn = llvm::cast<llvm::Function>(module->getOrInsertFunction(name, fn_type).getCallee());
            value = call_intrin(llvm_type_of(op->type), lanes, fn,
                                {codegen(x), llvm::ConstantInt::get(i32_t, *k)});
            return;
        }
    } else if (op->is_intrinsic(Call::shift_left) && target_vscale() == 0 && !simd_intrinsics_disabled()) {
        if (Expr e = fuse_bit_field_shifts(op); e.defined()) {
            internal_assert(effective_intrinsics == &intrinsics_neon &&
                            effective_intrinsics->count("shift_left"));
            value = codegen(e);
            return;
        }
    } else if (op->is_intrinsic(Call::round)) {
        // llvm's roundeven intrinsic reliably lowers to the correct
        // instructions on aarch64, but despite having the same instruction
        // available, it doesn't seem to work for arm-32.
        if (target.bits == 32) {
            // So let's call the fallback to make sure it's vectorizable.
            value = codegen(lower_round_to_nearest_ties_to_even(op->args[0]));
            return;
        }
    } else if (op->is_intrinsic(Call::round_half_away)) {
        // As for round: frinta is only reliable on aarch64.
        if (target.bits == 32) {
            value = codegen(lower_round_half_away_from_zero(op->args[0]));
            return;
        }
    }

    if (op->type.is_vector()) {
        vector<Expr> matches;
        for (const Pattern &pattern : calls) {
            if (expr_match(pattern.pattern, op, matches)) {
                if (pattern.intrin.find("shift_right_narrow") != string::npos) {
                    // The shift_right_narrow patterns need the shift to be constant in [1, output_bits].
                    auto const_b = as_const_uint(matches[1]);
                    if (!const_b || *const_b == 0 || (int)*const_b > op->type.bits()) {
                        continue;
                    }
                }
                if (target.bits == 32 && pattern.intrin.find("shift_right") != string::npos) {
                    // The 32-bit ARM backend wants right shifts as negative values.
                    matches[1] = simplify(-cast(matches[1].type().with_code(halide_type_int), matches[1]));
                }
                value = call_overloaded_intrin(op->type, pattern.intrin, matches);
                if (value) {
                    return;
                }
            }
        }

        // If we didn't find a pattern, try rewriting any saturating casts.
        static const vector<pair<Expr, Expr>> cast_rewrites = {
            // Double or triple narrowing saturating casts are better expressed as
            // combinations of single narrowing saturating casts.
            {u8_sat(wild_u32x_), u8_sat(u16_sat(wild_u32x_))},
            {u8_sat(wild_i32x_), u8_sat(i16_sat(wild_i32x_))},
            {u8_sat(wild_f32x_), u8_sat(i16_sat(wild_f32x_))},
            {i8_sat(wild_u32x_), i8_sat(u16_sat(wild_u32x_))},
            {i8_sat(wild_i32x_), i8_sat(i16_sat(wild_i32x_))},
            {i8_sat(wild_f32x_), i8_sat(i16_sat(wild_f32x_))},
            {u16_sat(wild_u64x_), u16_sat(u32_sat(wild_u64x_))},
            {u16_sat(wild_i64x_), u16_sat(i32_sat(wild_i64x_))},
            {u16_sat(wild_f64x_), u16_sat(i32_sat(wild_f64x_))},
            {i16_sat(wild_u64x_), i16_sat(u32_sat(wild_u64x_))},
            {i16_sat(wild_i64x_), i16_sat(i32_sat(wild_i64x_))},
            {i16_sat(wild_f64x_), i16_sat(i32_sat(wild_f64x_))},
            {u8_sat(wild_u64x_), u8_sat(u16_sat(u32_sat(wild_u64x_)))},
            {u8_sat(wild_i64x_), u8_sat(i16_sat(i32_sat(wild_i64x_)))},
            {u8_sat(wild_f64x_), u8_sat(i16_sat(i32_sat(wild_f64x_)))},
            {i8_sat(wild_u64x_), i8_sat(u16_sat(u32_sat(wild_u64x_)))},
            {i8_sat(wild_i64x_), i8_sat(i16_sat(i32_sat(wild_i64x_)))},
            {i8_sat(wild_f64x_), i8_sat(i16_sat(i32_sat(wild_f64x_)))},
        };
        for (const auto &i : cast_rewrites) {
            if (expr_match(i.first, op, matches)) {
                Expr replacement = substitute("*", matches[0], with_lanes(i.second, op->type.lanes()));
                value = codegen(replacement);
                return;
            }
        }
    }

    if (target.has_feature(Target::ARMFp16)) {
        auto it = float16_transcendental_remapping.find(op->name);
        if (it != float16_transcendental_remapping.end()) {
            // This op doesn't have float16 native function.
            // So we call float32 equivalent func with native type conversion between fp16 and fp32
            // instead of emulated equivalent code as in EmulatedFloat16Math.cpp
            std::vector<Expr> new_args(op->args.size());
            for (size_t i = 0; i < op->args.size(); i++) {
                new_args[i] = cast(Float(32, op->args[i].type().lanes()), op->args[i]);
            }
            const auto &fp32_func_name = it->second;
            Expr e = Call::make(Float(32, op->type.lanes()), fp32_func_name, new_args, op->call_type,
                                op->func, op->value_index, op->image, op->param);
            value = codegen(cast(Float(16, e.type().lanes()), e));
            return;
        }
    }

    if (op->is_intrinsic(Call::get_runtime_streaming_vscale)) {
        // This intrin function must be defined independently.
        // Otherwise, vscale_range(n, n) attribute is added and llvm compiler optimize away the runtime call,
        // which makes runtime assertion of vscale useless.
        llvm::Function *fn = module->getFunction(op->name);
        if (!fn) {
            FunctionType *func_t = FunctionType::get(i32_t, {}, false);
            fn = llvm::Function::Create(func_t, llvm::Function::InternalLinkage, op->name, module.get());

            llvm::BasicBlock *block = llvm::BasicBlock::Create(module->getContext(), "entry", fn);
            IRBuilderBase::InsertPointGuard insert_point_guard(*builder);
            // This code belongs to another function, with no debug info.
            builder->SetCurrentDebugLocation(DebugLoc());
            builder->SetInsertPoint(block);

            // Body
            FunctionType *intrin_fn_type = FunctionType::get(i64_t, {}, false);
            FunctionCallee intrin_fn = module->getOrInsertFunction("llvm.aarch64.sme.cntsd", intrin_fn_type);  // codespell:ignore sme
            CallInst *intrin_call = builder->CreateCall(intrin_fn, {});
            Value *i32_cntsd = builder->CreateIntCast(intrin_call, i32_t, false);
            // Divide by 2, as cnts"d" returns the number of lanes for 64bit type, while vscale=1 means 128bit.
            Value *ret = builder->CreateLShr(i32_cntsd, ConstantInt::get(i32_t, 1));
            builder->CreateRet(ret);

            // To avoid vscale_range(n,n) added in CodeGen_Internal
            fn->addFnAttr(llvm::Attribute::getWithVScaleRangeArgs(*context, 1, 16));
            fn->addFnAttr(llvm::Attribute::NoInline);
            internal_assert(!verifyFunction(*fn, &llvm::errs()));
        }
        value = builder->CreateCall(fn, {});
        return;
    }

    CodeGen_CPU::visit(op);
}

Value *CodeGen_ARM::call_overloaded_intrin(const Type &result_type, const std::string &name, const std::vector<Expr> &args) {
    return CodeGen_CPU::call_overloaded_intrin(result_type, name, args, *effective_intrinsics);
}

void CodeGen_ARM::visit(const LT *op) {
    if (op->a.type().is_float() && op->type.is_vector()) {
        // Fast-math flags confuse LLVM's aarch64 backend, so
        // temporarily clear them for this instruction.
        // See https://bugs.llvm.org/show_bug.cgi?id=45036
        llvm::IRBuilderBase::FastMathFlagGuard guard(*builder);
        builder->clearFastMathFlags();
        CodeGen_CPU::visit(op);
        return;
    }

    CodeGen_CPU::visit(op);
}

void CodeGen_ARM::visit(const LE *op) {
    if (op->a.type().is_float() && op->type.is_vector()) {
        // Fast-math flags confuse LLVM's aarch64 backend, so
        // temporarily clear them for this instruction.
        // See https://bugs.llvm.org/show_bug.cgi?id=45036
        llvm::IRBuilderBase::FastMathFlagGuard guard(*builder);
        builder->clearFastMathFlags();
        CodeGen_CPU::visit(op);
        return;
    }

    CodeGen_CPU::visit(op);
}

void CodeGen_ARM::codegen_vector_reduce(const VectorReduce *op, const Expr &init) {
    if (simd_intrinsics_disabled()) {
        CodeGen_CPU::codegen_vector_reduce(op, init);
        return;
    }

    if (codegen_matmul_vector_reduce(op, init)) {
        return;
    }
    if (codegen_dot_product_vector_reduce(op, init)) {
        return;
    }
    if (codegen_pairwise_vector_reduce(op, init)) {
        return;
    }
    if (codegen_across_vector_reduce(op, init)) {
        return;
    }
    CodeGen_CPU::codegen_vector_reduce(op, init);
}

// For each lane of a vector, find the expression and lane that it is a copy
// of, looking through shuffles and broadcasts.
void find_lane_sources(const Expr &e, vector<pair<Expr, int>> &sources) {
    if (const Shuffle *s = e.as<Shuffle>()) {
        vector<pair<Expr, int>> inputs;
        for (const Expr &v : s->vectors) {
            find_lane_sources(v, inputs);
        }
        for (int i : s->indices) {
            sources.push_back(inputs[i]);
        }
    } else if (const Broadcast *b = e.as<Broadcast>()) {
        vector<pair<Expr, int>> inputs;
        find_lane_sources(b->value, inputs);
        for (int i = 0; i < b->lanes; i++) {
            sources.insert(sources.end(), inputs.begin(), inputs.end());
        }
    } else {
        for (int i = 0; i < e.type().lanes(); i++) {
            sources.emplace_back(e, i);
        }
    }
}

// Whether each lane of the result of a call depends only on the same lane of
// its arguments.
bool is_lane_wise(const Call *op) {
    static const Call::IntrinsicOp lane_wise_intrinsics[] = {
        Call::abs,
        Call::absd,
        Call::bitwise_and,
        Call::bitwise_not,
        Call::bitwise_or,
        Call::bitwise_xor,
        Call::count_leading_zeros,
        Call::count_trailing_zeros,
        Call::div_round_to_zero,
        Call::halving_add,
        Call::halving_sub,
        Call::mod_round_to_zero,
        Call::mul_shift_right,
        Call::popcount,
        Call::rounding_halving_add,
        Call::rounding_mul_shift_right,
        Call::rounding_shift_left,
        Call::rounding_shift_right,
        Call::saturating_add,
        Call::saturating_cast,
        Call::saturating_sub,
        Call::shift_left,
        Call::shift_right,
        Call::widen_right_add,
        Call::widen_right_mul,
        Call::widen_right_sub,
        Call::widening_add,
        Call::widening_mul,
        Call::widening_shift_left,
        Call::widening_shift_right,
        Call::widening_sub,
    };
    for (const Expr &arg : op->args) {
        if (!arg.type().is_scalar() && arg.type().lanes() != op->type.lanes()) {
            return false;
        }
    }
    for (Call::IntrinsicOp i : lane_wise_intrinsics) {
        if (op->is_intrinsic(i)) {
            return true;
        }
    }
    return false;
}

// Returns an expression equal to Shuffle::make({e}, indices), with the shuffle
// pushed down through lane-wise operations (casts, arithmetic, selects and
// lane-wise intrinsics) and merged with the shuffles and broadcasts below
// them. Shuffles of the same lanes of the same values give equal results, so
// this can be used to check which lanes of e are copies of each other, even
// when lane-wise operations are applied after the copying. It also computes
// any lane-wise operations once per selected lane, rather than once per lane
// of e.
Expr shuffle_lanes(const Expr &e, const vector<int> &indices) {
    const int lanes = (int)indices.size();
    auto recurse = [&](const Expr &x) {
        return x.type().is_scalar() ? x : shuffle_lanes(x, indices);
    };
    if (e.type().is_scalar()) {
        return lanes == 1 ? e : Broadcast::make(e, lanes);
    } else if (e.as<Shuffle>() || e.as<Broadcast>()) {
        // Gather the distinct values that the selected lanes are copies of.
        vector<pair<Expr, int>> sources;
        find_lane_sources(e, sources);
        vector<Expr> leaves;
        vector<int> leaf_start, leaf_indices;
        int total_lanes = 0;
        for (int i : indices) {
            const auto &[leaf, lane] = sources[i];
            size_t l = 0;
            while (l < leaves.size() && !leaves[l].same_as(leaf) && !equal(leaves[l], leaf)) {
                l++;
            }
            if (l == leaves.size()) {
                leaves.push_back(leaf);
                leaf_start.push_back(total_lanes);
                total_lanes += leaf.type().lanes();
            }
            leaf_indices.push_back(leaf_start[l] + lane);
        }
        if (leaves.size() == 1) {
            return shuffle_lanes(leaves[0], leaf_indices);
        }
        return Shuffle::make(leaves, leaf_indices);
    } else if (const Cast *op = e.as<Cast>()) {
        return Cast::make(op->type.with_lanes(lanes), recurse(op->value));
    } else if (const Reinterpret *op = e.as<Reinterpret>();
               op && op->value.type().lanes() == op->type.lanes()) {
        return Reinterpret::make(op->type.with_lanes(lanes), recurse(op->value));
    } else if (const Not *op = e.as<Not>()) {
        return Not::make(recurse(op->a));
    } else if (const Select *op = e.as<Select>()) {
        return Select::make(recurse(op->condition), recurse(op->true_value), recurse(op->false_value));
    } else if (const Call *op = e.as<Call>(); op && is_lane_wise(op)) {
        vector<Expr> args;
        args.reserve(op->args.size());
        for (const Expr &arg : op->args) {
            args.push_back(recurse(arg));
        }
        return Call::make(op->type.with_lanes(lanes), op->name, args, op->call_type,
                          op->func, op->value_index, op->image, op->param);
    }

    auto binary = [&](auto *op) -> Expr {
        using T = std::remove_const_t<std::remove_pointer_t<decltype(op)>>;
        return T::make(recurse(op->a), recurse(op->b));
    };
    switch (e.node_type()) {
    case IRNodeType::Add:
        return binary(e.as<Add>());
    case IRNodeType::Sub:
        return binary(e.as<Sub>());
    case IRNodeType::Mul:
        return binary(e.as<Mul>());
    case IRNodeType::Div:
        return binary(e.as<Div>());
    case IRNodeType::Mod:
        return binary(e.as<Mod>());
    case IRNodeType::Min:
        return binary(e.as<Min>());
    case IRNodeType::Max:
        return binary(e.as<Max>());
    case IRNodeType::EQ:
        return binary(e.as<EQ>());
    case IRNodeType::NE:
        return binary(e.as<NE>());
    case IRNodeType::LT:
        return binary(e.as<LT>());
    case IRNodeType::LE:
        return binary(e.as<LE>());
    case IRNodeType::GT:
        return binary(e.as<GT>());
    case IRNodeType::GE:
        return binary(e.as<GE>());
    case IRNodeType::And:
        return binary(e.as<And>());
    case IRNodeType::Or:
        return binary(e.as<Or>());
    default:
        break;
    }

    // Anything else is opaque.
    bool identity = lanes == e.type().lanes();
    for (int i = 0; identity && i < lanes; i++) {
        identity = indices[i] == i;
    }
    return identity ? e : Shuffle::make({e}, indices);
}

// Given a 32-lane vector with lanes indexed as 16 * outer + 8 * inner + k,
// if it does not depend on the inner index (stride == 8) or the outer index
// (stride == 16), return the 16 lanes where that index is zero. Otherwise,
// return an undefined Expr.
Expr tile_rows(const Expr &e, int stride) {
    vector<int> lo, hi;
    for (int i = 0; i < 32; i++) {
        if ((i & stride) == 0) {
            lo.push_back(i);
            hi.push_back(i + stride);
        }
    }
    Expr rows = shuffle_lanes(e, lo);
    return equal(rows, shuffle_lanes(e, hi)) ? rows : Expr();
}

bool CodeGen_ARM::codegen_matmul_vector_reduce(const VectorReduce *op, const Expr &init) {
    // smmla, ummla and usmmla compute a 2x2 tile of 32-bit dot products of
    // 8-bit values:
    //   acc[2 * i + j] += sum_{k < 8} a[8 * i + k] * b[8 * j + k]
    // where a and b each hold two rows of eight values. Look for a 32 -> 4
    // lane sum of products where lane 16 * i + 8 * j + k of one operand only
    // depends on i and k, and the same lane of the other operand only depends
    // on j and k. Everything else is left to the dot product patterns.
    if (op->op != VectorReduce::Add ||
        op->type.lanes() != 4 ||
        op->value.type().lanes() != 32 ||
        !target.has_feature(Target::ARMI8MM) ||
        target.bits != 64 ||
        target_vscale() != 0) {
        return false;
    }

    static const Expr patterns[] = {
        i32(widening_mul(wild_i8x_, wild_i8x_)),
        i32(widening_mul(wild_u8x_, wild_u8x_)),
        u32(widening_mul(wild_u8x_, wild_u8x_)),
        i32(widening_mul(wild_u8x_, wild_i8x_)),
        i32(widening_mul(wild_i8x_, wild_u8x_)),
    };

    vector<Expr> matches;
    for (const Expr &p : patterns) {
        if (!expr_match(p, op->value, matches)) {
            continue;
        }

        // One operand's rows are the tile's rows, and the other's are its
        // columns. Each is a pair of rows of eight values in a 16-lane vector.
        Expr a = tile_rows(matches[0], 8), b = tile_rows(matches[1], 16);
        if (!a.defined() || !b.defined()) {
            a = tile_rows(matches[1], 8);
            b = tile_rows(matches[0], 16);
        }
        if (!a.defined() || !b.defined()) {
            return false;
        }

        Expr acc = init.defined() ? init : make_zero(op->type);

        // usmmla needs the unsigned operand first. Swapping the operands
        // computes the transpose of the tile, so transpose the accumulator on
        // the way in and the result on the way out.
        const vector<int> transpose = {0, 2, 1, 3};
        bool transposed = a.type().is_int() && b.type().is_uint();
        if (transposed) {
            std::swap(a, b);
            acc = Shuffle::make({acc}, transpose);
        }

        Value *v = call_overloaded_intrin(op->type, "matmul_2x2x8", {acc, a, b});
        if (!v) {
            return false;
        }
        if (transposed) {
            string n = unique_name('t');
            sym_push(n, v);
            v = codegen(Shuffle::make({Variable::make(op->type, n)}, transpose));
            sym_pop(n);
        }
        value = v;
        return true;
    }

    return false;
}

bool CodeGen_ARM::codegen_dot_product_vector_reduce(const VectorReduce *op, const Expr &init) {
    if (op->op != VectorReduce::Add) {
        return false;
    }

    struct Pattern {
        VectorReduce::Operator reduce_op;
        int factor;
        Expr pattern;
        const char *intrin;
        Target::Feature required_feature;
        std::vector<int> extra_operands;
    };

    static const Pattern patterns[] = {
        {VectorReduce::Add, 4, i32(widening_mul(wild_i8x_, wild_i8x_)), "dot_product", Target::ARMDotProd},
        {VectorReduce::Add, 4, i32(widening_mul(wild_u8x_, wild_u8x_)), "dot_product", Target::ARMDotProd},
        {VectorReduce::Add, 4, u32(widening_mul(wild_u8x_, wild_u8x_)), "dot_product", Target::ARMDotProd},
        {VectorReduce::Add, 4, i32(widening_mul(wild_i8x_, wild_i8x_)), "dot_product", Target::SVE2},
        {VectorReduce::Add, 4, i32(widening_mul(wild_u8x_, wild_u8x_)), "dot_product", Target::SVE2},
        {VectorReduce::Add, 4, u32(widening_mul(wild_u8x_, wild_u8x_)), "dot_product", Target::SVE2},
        {VectorReduce::Add, 4, i64(widening_mul(wild_i16x_, wild_i16x_)), "dot_product", Target::SVE2},
        {VectorReduce::Add, 4, i64(widening_mul(wild_u16x_, wild_u16x_)), "dot_product", Target::SVE2},
        {VectorReduce::Add, 4, u64(widening_mul(wild_u16x_, wild_u16x_)), "dot_product", Target::SVE2},
        // Mixed-sign dot products.
        {VectorReduce::Add, 4, i32(widening_mul(wild_u8x_, wild_i8x_)), "dot_product", Target::ARMI8MM},
        {VectorReduce::Add, 4, i32(widening_mul(wild_i8x_, wild_u8x_)), "dot_product", Target::ARMI8MM},
        // A sum is the same as a dot product with a vector of ones, and this appears to
        // be a bit faster.
        {VectorReduce::Add, 4, i32(wild_i8x_), "dot_product", Target::ARMDotProd, {1}},
        {VectorReduce::Add, 4, i32(wild_u8x_), "dot_product", Target::ARMDotProd, {1}},
        {VectorReduce::Add, 4, u32(wild_u8x_), "dot_product", Target::ARMDotProd, {1}},
        {VectorReduce::Add, 4, i32(wild_i8x_), "dot_product", Target::SVE2, {1}},
        {VectorReduce::Add, 4, i32(wild_u8x_), "dot_product", Target::SVE2, {1}},
        {VectorReduce::Add, 4, u32(wild_u8x_), "dot_product", Target::SVE2, {1}},
        {VectorReduce::Add, 4, i64(wild_i16x_), "dot_product", Target::SVE2, {1}},
        {VectorReduce::Add, 4, i64(wild_u16x_), "dot_product", Target::SVE2, {1}},
        {VectorReduce::Add, 4, u64(wild_u16x_), "dot_product", Target::SVE2, {1}},
    };

    int factor = op->value.type().lanes() / op->type.lanes();
    vector<Expr> matches;
    for (const Pattern &p : patterns) {
        if (op->op != p.reduce_op || factor % p.factor != 0) {
            continue;
        }
        if (!target.has_feature(p.required_feature) &&
            !(in_streaming && p.required_feature == Target::SVE2)) {
            continue;
        }
        if (expr_match(p.pattern, op->value, matches)) {
            if (factor != p.factor) {
                Expr equiv = VectorReduce::make(op->op, op->value, op->value.type().lanes() / p.factor);
                equiv = VectorReduce::make(op->op, equiv, op->type.lanes());
                codegen_vector_reduce(equiv.as<VectorReduce>(), init);
                return true;
            }

            for (int i : p.extra_operands) {
                matches.push_back(make_const(matches[0].type(), i));
            }

            Expr i = init;
            if (!i.defined()) {
                i = make_zero(op->type);
            }

            if (matches[0].type() != matches[1].type()) {
                // The mixed-sign dot product (usdot) takes its unsigned
                // operand first, so we can't move a broadcast as below. LLVM
                // matches a broadcast unsigned operand to the indexed sudot.
                if (matches[0].type().is_int()) {
                    std::swap(matches[0], matches[1]);
                }
            } else if (const Shuffle *s = matches[0].as<Shuffle>()) {
                if (s->is_broadcast()) {
                    // LLVM wants the broadcast as the second operand for the broadcasting
                    // variant of udot/sdot.
                    std::swap(matches[0], matches[1]);
                }
            }

            if (Value *v = call_overloaded_intrin(op->type, p.intrin, {i, matches[0], matches[1]})) {
                value = v;
                return true;
            }
        }
    }

    return false;
}

bool CodeGen_ARM::codegen_pairwise_vector_reduce(const VectorReduce *op, const Expr &init) {
    if (op->op != VectorReduce::Add &&
        op->op != VectorReduce::Max &&
        op->op != VectorReduce::Min) {
        return false;
    }

    // TODO: Move this to be patterns? The patterns are pretty trivial, but some
    // of the other logic is tricky.
    int factor = op->value.type().lanes() / op->type.lanes();
    const char *intrin = nullptr;
    vector<Expr> intrin_args;
    Expr accumulator = init;
    if (op->op == VectorReduce::Add && factor == 2) {
        Type narrow_type = op->type.narrow().with_lanes(op->value.type().lanes());
        Expr narrow = lossless_cast(narrow_type, op->value);
        if (!narrow.defined() && op->type.is_int()) {
            // We can also safely accumulate from a uint into a
            // wider int, because the addition uses at most one
            // extra bit.
            narrow = lossless_cast(narrow_type.with_code(Type::UInt), op->value);
        }
        if (narrow.defined()) {
            if (init.defined() && (target.bits == 32 || (target_vscale() > 0))) {
                // On 32-bit or SVE2, we have an intrinsic for widening add-accumulate.
                // TODO: this could be written as a pattern with widen_right_add (#6951).
                intrin = "pairwise_widening_add_accumulate";
                intrin_args = {accumulator, narrow};
                accumulator = Expr();
            } else if (target_vscale() > 0) {
                intrin = "pairwise_widening_add_accumulate";
                intrin_args = {Expr(0), narrow};
                accumulator = Expr();
            } else {
                // On 64-bit, LLVM pattern matches widening add-accumulate if
                // we give it the widening add.
                intrin = "pairwise_widening_add";
                intrin_args = {narrow};
            }
        } else if (target_vscale() == 0) {
            // Exclude SVE, as it process lanes in different order (even/odd wise) than NEON
            intrin = "pairwise_add";
            intrin_args = {op->value};
        }
    } else if (op->op == VectorReduce::Min && factor == 2 && target_vscale() == 0) {
        intrin = "pairwise_min";
        intrin_args = {op->value};
    } else if (op->op == VectorReduce::Max && factor == 2 && target_vscale() == 0) {
        intrin = "pairwise_max";
        intrin_args = {op->value};
    }

    if (intrin) {
        if (Value *v = call_overloaded_intrin(op->type, intrin, intrin_args)) {
            value = v;
            if (accumulator.defined()) {
                // We still have an initial value to take care of
                string n = unique_name('t');
                sym_push(n, value);
                Expr v = Variable::make(accumulator.type(), n);
                switch (op->op) {
                case VectorReduce::Add:
                    accumulator += v;
                    break;
                case VectorReduce::Min:
                    accumulator = min(accumulator, v);
                    break;
                case VectorReduce::Max:
                    accumulator = max(accumulator, v);
                    break;
                default:
                    internal_error << "unreachable";
                }
                codegen(accumulator);
                sym_pop(n);
            }
            return true;
        }
    }

    return false;
}

bool CodeGen_ARM::codegen_across_vector_reduce(const VectorReduce *op, const Expr &init) {
    if (target_vscale() == 0) {
        // Leave this to vanilla codegen to emit "llvm.vector.reduce." intrinsic,
        return false;
    }

    if (op->op != VectorReduce::Add &&
        op->op != VectorReduce::Mul &&
        op->op != VectorReduce::Max &&
        op->op != VectorReduce::Min) {
        return false;
    }

    Expr val = op->value;
    const int output_lanes = op->type.lanes();
    const int native_lanes = natural_vector_size(op->type);
    const int input_lanes = val.type().lanes();

    if (output_lanes != 1 || input_lanes < 2) {
        return false;
    }

    if (input_lanes % native_lanes == 0) {
        // Leave this to vanilla codegen to emit "llvm.vector.reduce." intrinsic
        return false;
    } else {
        // Create equivalent where lanes==native_lanes*n by padding data which doesn't affect the result
        Expr padding;
        const int inactive_lanes = align_up(input_lanes, native_lanes) - input_lanes;
        Expr (*binop)(Expr, Expr) = nullptr;
        Type elt = op->type.element_of();

        switch (op->op) {
        case VectorReduce::Add:
            padding = make_zero(elt.with_lanes(inactive_lanes));
            binop = Add::make;
            break;
        case VectorReduce::Mul:
            padding = make_one(elt.with_lanes(inactive_lanes));
            binop = Mul::make;
            break;
        case VectorReduce::Min:
            padding = elt.with_lanes(inactive_lanes).max();
            binop = Min::make;
            break;
        case VectorReduce::Max:
            padding = elt.with_lanes(inactive_lanes).min();
            binop = Max::make;
            break;
        default:
            internal_error << "unreachable";
        }

        Expr equiv = VectorReduce::make(op->op, Shuffle::make_concat({val, padding}), 1);
        if (init.defined()) {
            equiv = binop(equiv, init);
        }
        equiv = common_subexpression_elimination(equiv);
        equiv.accept(this);
        return true;
    }

    return false;
}

Type CodeGen_ARM::upgrade_type_for_arithmetic(const Type &t) const {
    if (is_float16_and_has_feature(t)) {
        return t;
    }
    return CodeGen_CPU::upgrade_type_for_arithmetic(t);
}

Type CodeGen_ARM::upgrade_type_for_argument_passing(const Type &t) const {
    if (is_float16_and_has_feature(t)) {
        return t;
    }
    return CodeGen_CPU::upgrade_type_for_argument_passing(t);
}

Type CodeGen_ARM::upgrade_type_for_storage(const Type &t) const {
    if (is_float16_and_has_feature(t)) {
        return t;
    }
    return CodeGen_CPU::upgrade_type_for_storage(t);
}

int CodeGen_ARM::natural_vector_size(const Halide::Type &t) const {
    internal_assert(t.bits() > 1) << "natural_vector_size requested with 1 bits\n";
    return native_vector_bits() / t.bits();
}

string CodeGen_ARM::mcpu_target() const {
    if (target.bits == 32) {
        if (target.has_feature(Target::ARMv7s)) {
            return "swift";
        } else if (target.has_feature(Target::ARMv82a)) {
            return "cortex-a55";
        } else if (target.has_feature(Target::ARMv8a)) {
            return "cortex-a32";
        } else {
            return "cortex-a9";
        }
    } else {
        if (target.os == Target::IOS || target.os == Target::MacOS) {
            if (target.has_feature(Target::ARM64eX1)) {
#if LLVM_VERSION >= 240
                return "apple-m6";
#else
                // apple-m6 (the first Apple CPU model in LLVM with native
                // FEAT_PAuth_LR and FEAT_CPA) requires LLVM 24+, whereas Halide
                // supports LLVM 22+; use apple-m5 (available in LLVM 22+) and
                // add +pauth-lr and +cpa explicitly in mattrs().
                return "apple-m5";
#endif
            } else if (target.os == Target::IOS && !target.has_feature(Target::Simulator)) {
                if (target.has_feature(Target::ARM64e)) {
                    return "apple-a12";
                }
                // Match Clang's getAArch64TargetCPUByTriple() floor for arm64
                // iOS deployment targets (iOS 26+: A12+, iOS 18+: A10+,
                // earlier: A7).
                const Target::OSVersion requested_os = resolve_requested_min_os_version(target);
                const Target::OSVersion effective_os =
                    requested_os.empty() ? default_min_os_version(Target::IOS) : requested_os;
                if (effective_os >= Target::OSVersion(26)) {
                    return "apple-a12";
                }
                if (effective_os >= Target::OSVersion(18)) {
                    return "apple-a10";
                }
                return "apple-a7";
            } else {
                // macOS and arm64 iOS Simulator both run on Apple Silicon (M1+),
                // matching Clang's getAArch64TargetCPUByTriple().
                return "apple-m1";
            }
        } else if (target.has_feature(Target::SVE2)) {
            return "cortex-x1";
        } else {
            return "generic";
        }
    }
}

string CodeGen_ARM::mcpu_tune() const {
    return mcpu_target();
}

string CodeGen_ARM::mattrs() const {
    std::vector<std::string_view> attrs;
    if (target.has_feature(Target::ARMFp16)) {
        attrs.emplace_back("+fullfp16");
    }
    if (target.has_feature(Target::ARMv8a)) {
        // The ARM (32-bit) backend calls this feature "v8"; the AArch64
        // backend calls it "v8a". The dotted sub-versions (v8.1a, v8.2a,
        // etc.) use the same names in both backends.
        attrs.emplace_back(target.bits == 32 ? "+v8" : "+v8a");
    }
    if (target.has_feature(Target::ARMv81a)) {
        attrs.emplace_back("+v8.1a");
    }
    if (target.has_feature(Target::ARMv82a)) {
        attrs.emplace_back("+v8.2a");
    }
    if (target.has_feature(Target::ARMv83a)) {
        attrs.emplace_back("+v8.3a");
    }
    if (target.has_feature(Target::ARMv84a)) {
        attrs.emplace_back("+v8.4a");
        if (target.has_feature(Target::ARMFp16)) {
            attrs.emplace_back("+fp16fml");
        }
    }
    if (target.has_feature(Target::ARMv85a)) {
        attrs.emplace_back("+v8.5a");
    }
    if (target.has_feature(Target::ARMv86a)) {
        attrs.emplace_back("+v8.6a");
    }
    if (target.has_feature(Target::ARMv87a)) {
        attrs.emplace_back("+v8.7a");
    }
    if (target.has_feature(Target::ARMv88a)) {
        attrs.emplace_back("+v8.8a");
    }
    if (target.has_feature(Target::ARMv89a)) {
        attrs.emplace_back("+v8.9a");
    }
    if (target.has_feature(Target::ARMDotProd)) {
        attrs.emplace_back("+dotprod");
    }
    if (target.has_feature(Target::ARMI8MM)) {
        attrs.emplace_back("+i8mm");
    }
    if (target.bits == 32) {
        if (target.has_feature(Target::ARMv7s)) {
            attrs.emplace_back("+neon");
        }
        if (!target.has_feature(Target::NoNEON)) {
            attrs.emplace_back("+neon");
        } else {
            attrs.emplace_back("-neon");
        }
    } else {
        // TODO: Should Halide's SVE flags be 64-bit only?
        // TODO: Should we add "-neon" if NoNEON is set? Does this make any sense?
        if (target.has_feature(Target::SVE2)) {
            attrs.emplace_back("+sve2");
        } else if (target.has_feature(Target::SVE)) {
            // TODO: https://github.com/halide/Halide/issues/8872
            // attrs.emplace_back("+sve");
        }
        if (target.has_feature(Target::SME2)) {
            attrs.emplace_back("+sme2");
        }
        if (target.os == Target::IOS || target.os == Target::MacOS) {
            attrs.emplace_back("+reserve-x18");
#if LLVM_VERSION < 240
            if (target.has_feature(Target::ARM64eX1)) {
                attrs.emplace_back("+pauth-lr");
                attrs.emplace_back("+cpa");
            }
#endif
        }
    }
    return join_strings(attrs, ",");
}

bool CodeGen_ARM::use_soft_float_abi() const {
    // One expects the flag is irrelevant on 64-bit, but we'll make the logic
    // exhaustive anyway. It is not clear the armv7s case is necessary either.
    return target.has_feature(Target::SoftFloatABI) ||
           (target.bits == 32 &&
            ((target.os == Target::Android) ||
             (target.os == Target::IOS && !target.has_feature(Target::ARMv7s))));
}

int CodeGen_ARM::native_vector_bits() const {
    return std::max(target_vscale(), 1) * 128;
}

bool CodeGen_ARM::supports_call_as_float16(const Call *op) const {
    bool is_fp16_native = float16_native_funcs.find(op->name) != float16_native_funcs.end();
    bool is_fp16_transcendental = float16_transcendental_remapping.find(op->name) != float16_transcendental_remapping.end();
    return target.has_feature(Target::ARMFp16) && (is_fp16_native || is_fp16_transcendental);
}

}  // namespace

std::unique_ptr<CodeGen_CPU> new_CodeGen_ARM(const Target &target) {
    return std::make_unique<CodeGen_ARM>(target);
}

#else  // WITH_ARM || WITH_AARCH64

std::unique_ptr<CodeGen_CPU> new_CodeGen_ARM(const Target &target) {
    user_error << "ARM not enabled for this build of Halide.\n";
    return nullptr;
}

#endif  // WITH_ARM || WITH_AARCH64

}  // namespace Internal
}  // namespace Halide
