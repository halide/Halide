#include <algorithm>
#include <limits>
#include <memory>
#include <numeric>
#include <set>
#include <sstream>

#include "CPlusPlusMangle.h"
#include "CSE.h"
#include "CodeGen_CPU.h"
#include "CodeGen_Internal.h"
#include "CodeGen_LLVM.h"
#include "CodeGen_Targets.h"
#include "Debug.h"
#include "Deinterleave.h"
#include "EmulateFloat16Math.h"
#include "ExprUsesVar.h"
#include "ExternFuncArgument.h"
#include "FindIntrinsics.h"
#include "IREquality.h"
#include "IROperator.h"
#include "IRPrinter.h"
#include "IntegerDivisionTable.h"
#include "JITModule.h"
#include "LLVM_Headers.h"
#include "LLVM_Runtime_Linker.h"
#include "Lerp.h"
#include "LowerParallelTasks.h"
#include "Pipeline.h"
#include "Simplify.h"
#include "StrictifyFloat.h"
#include "Util.h"

// MSVC won't set __cplusplus correctly unless certain compiler flags are set
// (and CMake doesn't set those flags for you even if you specify C++17),
// so we need to check against _MSVC_LANG as well, for completeness.
#if !(__cplusplus >= 201703L || _MSVC_LANG >= 201703L)
#error "Halide requires C++17 or later; please upgrade your compiler."
#endif

namespace Halide {

std::unique_ptr<llvm::Module> codegen_llvm(const Module &module, llvm::LLVMContext &context,
                                           const Internal::StmtSourceMap *debug_source) {
    std::unique_ptr<Internal::CodeGen_LLVM> cg(Internal::CodeGen_LLVM::new_for_target(module.target(), context));
    cg->debug_source = debug_source;
    return cg->compile(module);
}

namespace Internal {

using namespace llvm;
using std::map;
using std::ostringstream;
using std::pair;
using std::string;
using std::vector;

// Define a local empty inline function for each target
// to disable initialization.
#define LLVM_TARGET(target)                    \
    inline void Initialize##target##Target() { \
    }
#include <llvm/Config/Targets.def>
#undef LLVM_TARGET

#define LLVM_ASM_PARSER(target)                   \
    inline void Initialize##target##AsmParser() { \
    }
#include <llvm/Config/AsmParsers.def>
#undef LLVM_ASM_PARSER

#define LLVM_ASM_PRINTER(target)                   \
    inline void Initialize##target##AsmPrinter() { \
    }
#include <llvm/Config/AsmPrinters.def>
#undef LLVM_ASM_PRINTER

#define InitializeTarget(target)          \
    LLVMInitialize##target##Target();     \
    LLVMInitialize##target##TargetInfo(); \
    LLVMInitialize##target##TargetMC();

#define InitializeAsmParser(target) \
    LLVMInitialize##target##AsmParser();

#define InitializeAsmPrinter(target) \
    LLVMInitialize##target##AsmPrinter();

// Override above empty init function with macro for supported targets.
#ifdef WITH_ARM
#define InitializeARMTarget() InitializeTarget(ARM)
#define InitializeARMAsmParser() InitializeAsmParser(ARM)
#define InitializeARMAsmPrinter() InitializeAsmPrinter(ARM)
#endif

#ifdef WITH_NVPTX
#define InitializeNVPTXTarget() InitializeTarget(NVPTX)
// #define InitializeNVPTXAsmParser() InitializeAsmParser(NVPTX) // there is no ASM parser for NVPTX
#define InitializeNVPTXAsmPrinter() InitializeAsmPrinter(NVPTX)
#endif

#ifdef WITH_AARCH64
#define InitializeAArch64Target() InitializeTarget(AArch64)
#define InitializeAArch64AsmParser() InitializeAsmParser(AArch64)
#define InitializeAArch64AsmPrinter() InitializeAsmPrinter(AArch64)
#endif

#ifdef WITH_HEXAGON
#define InitializeHexagonTarget() InitializeTarget(Hexagon)
#define InitializeHexagonAsmParser() InitializeAsmParser(Hexagon)
#define InitializeHexagonAsmPrinter() InitializeAsmPrinter(Hexagon)
#endif

#ifdef WITH_POWERPC
#define InitializePowerPCTarget() InitializeTarget(PowerPC)
#define InitializePowerPCAsmParser() InitializeAsmParser(PowerPC)
#define InitializePowerPCAsmPrinter() InitializeAsmPrinter(PowerPC)
#endif

#ifdef WITH_RISCV
#define InitializeRISCVTarget() InitializeTarget(RISCV)
#define InitializeRISCVAsmParser() InitializeAsmParser(RISCV)
#define InitializeRISCVAsmPrinter() InitializeAsmPrinter(RISCV)
#endif

#ifdef WITH_X86
#define InitializeX86Target() InitializeTarget(X86)
#define InitializeX86AsmParser() InitializeAsmParser(X86)
#define InitializeX86AsmPrinter() InitializeAsmPrinter(X86)
#endif

#ifdef WITH_WEBASSEMBLY
#define InitializeWebAssemblyTarget() InitializeTarget(WebAssembly)
#define InitializeWebAssemblyAsmParser() InitializeAsmParser(WebAssembly)
#define InitializeWebAssemblyAsmPrinter() InitializeAsmPrinter(WebAssembly)
#endif

namespace {

// AArch64's full-width non-temporal vector accesses are LDNP/STNP pairs of
// 128-bit NEON registers. Keeping streaming slices at least this wide gives
// LLVM a 256-bit access that it can select to those instructions instead of
// splitting it into ordinary 128-bit loads or stores before instruction
// selection. Other backends can still legalize this width as needed.
constexpr int minimum_streaming_vector_bits = 256;

llvm::Value *CreateConstGEP1_32(IRBuilderBase *builder, llvm::Type *gep_type,
                                Value *ptr, unsigned index) {
    return builder->CreateConstGEP1_32(gep_type, ptr, index);
}

llvm::Value *CreateInBoundsGEP(IRBuilderBase *builder, llvm::Type *gep_type,
                               Value *ptr, ArrayRef<Value *> index_list) {
    return builder->CreateInBoundsGEP(gep_type, ptr, index_list);
}

// Get the LLVM linkage corresponding to a Halide linkage type.
llvm::GlobalValue::LinkageTypes llvm_linkage(LinkageType t) {
    switch (t) {
    case LinkageType::ExternalPlusArgv:
    case LinkageType::ExternalPlusMetadata:
    case LinkageType::External:
        return llvm::GlobalValue::ExternalLinkage;
    case LinkageType::Internal:
        // Not PrivateLinkage: on Mach-O that emits an assembler-local label
        // instead of a symbol, so the function would not get an atom of its
        // own and the linker could strip or move it with its neighbor.
        return llvm::GlobalValue::InternalLinkage;
    }
    internal_error << "Unknown LinkageType\n";
    return llvm::GlobalValue::ExternalLinkage;
}

}  // namespace

struct CodeGen_LLVM::DebugInfo {
    // What the debug info points into, which is own_source if compile() had
    // to print it itself.
    StmtSourceMap own_source;
    const StmtSourceMap *source = nullptr;

    std::unique_ptr<DIBuilder> builder;
    DICompileUnit *unit = nullptr;
    DIFile *file = nullptr;
    unsigned pointer_bits = 64;

    // Where the function compile() is generating starts in source.
    std::optional<StmtSourceMap::Function> function;

    // Called before compile() generates the function at the given index of
    // its Module.
    void set_function(size_t index, const LoweredFunc &f) {
        if (!source->functions.empty()) {
            function = source->functions[index];
            return;
        }
        // The source is the conceptual Stmt, which the functions themselves
        // are not in. Each starts where the first of its code that is in it
        // does.
        class FirstPrinted : public IRGraphVisitor {
            using IRGraphVisitor::include;
            void include(const Expr &e) override {
                if (!found && !(found = source.find(e.get(), 0))) {
                    IRGraphVisitor::include(e);
                }
            }
            void include(const Stmt &s) override {
                if (!found && !(found = source.find(s.get(), 0))) {
                    IRGraphVisitor::include(s);
                }
            }

        public:
            const StmtSourceMap &source;
            const StmtSourceMap::Location *found = nullptr;
            explicit FirstPrinted(const StmtSourceMap &source)
                : source(source) {
            }
        } first(*source);
        first(f.body);
        function = StmtSourceMap::Function{f.name, 0, 1, 1};
        if (first.found) {
            function->start = first.found->start;
            function->line = first.found->line;
            function->column = first.found->column;
        }
    }

    // The innermost scope of the code being generated: the current function,
    // or a loop within it. Null outside of functions from the source map.
    DIScope *scope = nullptr;

    // The location new instructions get, and where printing of the IR node
    // it belongs to began.
    DILocation *location = nullptr;
    uint32_t location_start = 0;

    std::vector<std::pair<Type, DIType *>> types;
    DIType *buffer_ptr_type = nullptr;

    // While this lives, the location is that of the given node, if it was
    // printed. Nodes made after printing, e.g. by codegen itself, keep the
    // location of the nearest printed node they are generated within. A null
    // DebugInfo does nothing.
    struct At {
        DebugInfo *const d;
        IRBuilderBase &b;
        DILocation *saved_location = nullptr;
        uint32_t saved_start = 0;

        At(DebugInfo *d, const IRNode *node, IRBuilderBase &b)
            : d(d), b(b) {
            if (!d) {
                return;
            }
            saved_location = d->location;
            saved_start = d->location_start;
            if (d->scope) {
                if (const StmtSourceMap::Location *l = d->source->find(node, d->location_start)) {
                    d->location = DILocation::get(d->scope->getContext(), l->line, l->column, d->scope);
                    d->location_start = l->start;
                }
                // Also undoes any change made by moving the insertion point.
                b.SetCurrentDebugLocation(d->location);
            }
        }

        ~At() {
            if (!d) {
                return;
            }
            d->location = saved_location;
            d->location_start = saved_start;
            if (d->scope) {
                b.SetCurrentDebugLocation(d->location);
            }
        }
    };

    // Null for types a debugger can't show.
    DIType *type_of(const Type &t) {
        for (const auto &[k, v] : types) {
            if (k == t) {
                return v;
            }
        }
        DIType *result = nullptr;
        if (t.is_handle()) {
            result = builder->createPointerType(nullptr, pointer_bits);
        } else if (t.is_vector()) {
            DIType *element = t.is_bool() ? nullptr : type_of(t.element_of());
            if (element) {
                Metadata *lanes = builder->getOrCreateSubrange(0, t.lanes());
                result = builder->createVectorType((uint64_t)t.bits() * t.lanes(), 0, element,
                                                   builder->getOrCreateArray({lanes}));
            }
        } else if (t.is_bool()) {
            result = builder->createBasicType("bool", 8, dwarf::DW_ATE_boolean);
        } else if (t.is_int() || t.is_uint() || (t.is_float() && !t.is_bfloat())) {
            unsigned encoding = t.is_int()  ? dwarf::DW_ATE_signed :
                                t.is_uint() ? dwarf::DW_ATE_unsigned :
                                              dwarf::DW_ATE_float;
            std::ostringstream name;
            name << t;
            result = builder->createBasicType(name.str(), t.bits(), encoding);
        }
        types.emplace_back(t, result);
        return result;
    }

    // The debug info points into source, a printing of input or of its
    // conceptual Stmt. If source is null, input is printed, or its conceptual
    // Stmt if conceptual is set.
    static std::unique_ptr<DebugInfo> make(llvm::Module &m, const Module &input, const Target &target,
                                           const StmtSourceMap *source, bool conceptual,
                                           StructType *buffer_t, StructType *type_t, StructType *dimension_t) {
        auto d = std::make_unique<DebugInfo>();
        if (source) {
            d->source = source;
        } else {
            if (conceptual) {
                d->own_source = print_with_source_map(input.get_conceptual_stmt());
                d->own_source.path = input.name() + ".conceptual.stmt";
            } else {
                d->own_source = print_with_source_map(input);
                d->own_source.path = input.name() + ".stmt";
            }
            d->source = &d->own_source;
        }
        internal_assert(d->source->functions.empty() || d->source->functions.size() == input.functions().size())
            << "The debug source of a Module must be a printing of that Module or of its conceptual Stmt\n";

        const bool codeview = target.os == Target::Windows;
        if (!m.getModuleFlag("Debug Info Version")) {
            m.addModuleFlag(llvm::Module::Warning, "Debug Info Version", DEBUG_METADATA_VERSION);
        }
        if (codeview) {
            if (!m.getModuleFlag("CodeView")) {
                m.addModuleFlag(llvm::Module::Warning, "CodeView", 1);
            }
        } else if (!m.getModuleFlag("Dwarf Version")) {
            // Version 5 could carry the text of the .stmt in the object, but
            // LLVM then describes many optimized variables with typed DWARF
            // expressions that gdb can't evaluate.
            m.addModuleFlag(llvm::Module::Max, "Dwarf Version", 4);
        }

        SmallString<256> path(d->source->path);
        if (std::error_code error = sys::fs::make_absolute(path)) {
            debug(1) << "Could not make " << d->source->path << " absolute: " << error.message() << "\n";
        }
        MD5 md5;
        md5.update(d->source->text);
        SmallString<32> checksum;
        MD5::MD5Result digest = md5.final();
        MD5::stringifyResult(digest, checksum);

        d->builder = std::make_unique<DIBuilder>(m);
        d->file = d->builder->createFile(sys::path::filename(path), sys::path::parent_path(path),
                                         DIFile::ChecksumInfo<StringRef>(DIFile::CSK_MD5, checksum));
        d->unit = d->builder->createCompileUnit(dwarf::DW_LANG_C99, d->file, "Halide",
                                                /* isOptimized */ true, "", 0, "");
        d->pointer_bits = target.bits;

        // Describe halide_buffer_t, so that the debugger can show buffers.
        const DataLayout &dl = m.getDataLayout();
        auto make_struct = [&](const char *name, StructType *st,
                               const std::vector<std::pair<const char *, DIType *>> &fields) -> DIType * {
            if (!st || st->getNumElements() != fields.size()) {
                return nullptr;
            }
            const StructLayout *layout = dl.getStructLayout(st);
            std::vector<Metadata *> members;
            for (size_t i = 0; i < fields.size(); i++) {
                if (!fields[i].second) {
                    return nullptr;
                }
                members.push_back(d->builder->createMemberType(
                    d->unit, fields[i].first, d->file, 0, fields[i].second->getSizeInBits(), 0,
                    (uint64_t)layout->getElementOffsetInBits(i), DINode::FlagZero, fields[i].second));
            }
            return d->builder->createStructType(d->unit, name, d->file, 0, (uint64_t)layout->getSizeInBits(), 0,
                                                DINode::FlagZero, nullptr, d->builder->getOrCreateArray(members));
        };
        DIType *u8 = d->type_of(UInt(8)), *u16 = d->type_of(UInt(16));
        DIType *i32 = d->type_of(Int(32)), *u32 = d->type_of(UInt(32)), *u64 = d->type_of(UInt(64));
        DIType *ptr = d->type_of(Handle());
        DIType *type = make_struct("halide_type_t", type_t, {{"code", u8}, {"bits", u8}, {"lanes", u16}});
        DIType *dim = make_struct("halide_dimension_t", dimension_t,
                                  {{"min", i32}, {"extent", i32}, {"stride", i32}, {"flags", u32}});
        DIType *dim_ptr = dim ? d->builder->createPointerType(dim, d->pointer_bits) : nullptr;
        DIType *buffer = make_struct("halide_buffer_t", buffer_t,
                                     {{"device", u64},
                                      {"device_interface", ptr},
                                      {"host", d->builder->createPointerType(u8, d->pointer_bits)},
                                      {"flags", u64},
                                      {"type", type},
                                      {"dimensions", i32},
                                      {"dim", dim_ptr},
                                      {"padding", ptr}});
        d->buffer_ptr_type = buffer ? d->builder->createPointerType(buffer, d->pointer_bits) : ptr;
        return d;
    }
};

CodeGen_LLVM::~CodeGen_LLVM() = default;

CodeGen_LLVM::CodeGen_LLVM(const Target &t)
    : builder(nullptr),

      target(t),

      wild_u1x_(Variable::make(UInt(1, 0), "*")),
      wild_i8x_(Variable::make(Int(8, 0), "*")),
      wild_u8x_(Variable::make(UInt(8, 0), "*")),
      wild_i16x_(Variable::make(Int(16, 0), "*")),
      wild_u16x_(Variable::make(UInt(16, 0), "*")),
      wild_i32x_(Variable::make(Int(32, 0), "*")),
      wild_u32x_(Variable::make(UInt(32, 0), "*")),
      wild_i64x_(Variable::make(Int(64, 0), "*")),
      wild_u64x_(Variable::make(UInt(64, 0), "*")),
      wild_f32x_(Variable::make(Float(32, 0), "*")),
      wild_f64x_(Variable::make(Float(64, 0), "*")),
      wild_bf16x_(Variable::make(BFloat(16, 0), "*")),

      wild_u1_(Variable::make(UInt(1), "*")),
      wild_i8_(Variable::make(Int(8), "*")),
      wild_u8_(Variable::make(UInt(8), "*")),
      wild_i16_(Variable::make(Int(16), "*")),
      wild_u16_(Variable::make(UInt(16), "*")),
      wild_i32_(Variable::make(Int(32), "*")),
      wild_u32_(Variable::make(UInt(32), "*")),
      wild_i64_(Variable::make(Int(64), "*")),
      wild_u64_(Variable::make(UInt(64), "*")),
      wild_f32_(Variable::make(Float(32), "*")),
      wild_f64_(Variable::make(Float(64), "*")),

      strict_float(t.has_feature(Target::StrictFloat)),
      llvm_large_code_model(t.has_feature(Target::LLVMLargeCodeModel)) {
    initialize_llvm();
}

void CodeGen_LLVM::set_context(llvm::LLVMContext &context) {
    this->context = &context;
#if LLVM_VERSION >= 240
    context.setLibraryOptions(get_llvm_library_options());
#endif
    set_effective_vscale(target_vscale());
}

std::unique_ptr<CodeGen_LLVM> CodeGen_LLVM::new_for_target(const Target &target, llvm::LLVMContext &context) {
    // Code generation inspects the target's features to decide which
    // instructions are available, so it expects a target with all implied
    // features already set (e.g. AVX2 implies AVX, SSE41, ...). This is
    // guaranteed for the module produced by lower(), and for the host target
    // used to compile JIT trampolines.
    std::unique_ptr<CodeGen_LLVM> result;
    if (target.arch == Target::X86) {
        result = new_CodeGen_X86(target);
    } else if (target.arch == Target::ARM) {
        result = new_CodeGen_ARM(target);
    } else if (target.arch == Target::POWERPC) {
        result = new_CodeGen_PowerPC(target);
    } else if (target.arch == Target::Hexagon) {
        result = new_CodeGen_Hexagon(target);
    } else if (target.arch == Target::WebAssembly) {
        result = new_CodeGen_WebAssembly(target);
    } else if (target.arch == Target::RISCV) {
        result = new_CodeGen_RISCV(target);
    }
    user_assert(result) << "Unknown target architecture: " << target.to_string() << "\n";
    result->set_context(context);
    return result;
}

void CodeGen_LLVM::initialize_llvm() {
    static std::once_flag init_llvm_once;
    std::call_once(init_llvm_once, []() {
        InitializeNativeTarget();
        InitializeNativeTargetAsmPrinter();
        InitializeNativeTargetAsmParser();

#define LLVM_TARGET(target) \
    Initialize##target##Target();
#include <llvm/Config/Targets.def>
#undef LLVM_TARGET

#define LLVM_ASM_PARSER(target) \
    Initialize##target##AsmParser();
#include <llvm/Config/AsmParsers.def>
#undef LLVM_ASM_PARSER

#define LLVM_ASM_PRINTER(target) \
    Initialize##target##AsmPrinter();
#include <llvm/Config/AsmPrinters.def>
#undef LLVM_ASM_PRINTER

#if defined(WITH_AARCH64) && LLVM_VERSION < 240
        // In LLVM 22-23, FEAT_CPA instruction selection (addpt/subpt/maddpt) is
        // gated on the hidden AArch64 cl::opt `aarch64-use-featcpa-codegen` in
        // addition to `+cpa` on the subtarget (`Subtarget->hasCPA()`). Set it
        // before HL_LLVM_ARGS so explicit user overrides still win; targets
        // without `+cpa` are unaffected. (LLVM 24+ uses per-context
        // LibraryOptions configured in get_target_options() instead.)
        auto &llvm_opts = cl::getRegisteredOptions();
        if (auto it = llvm_opts.find("aarch64-use-featcpa-codegen"); it != llvm_opts.end()) {
            if (it->second->getNumOccurrences() == 0) {
                it->second->addOccurrence(1, "aarch64-use-featcpa-codegen", "true");
            }
        }
#endif

        // You can hack in command-line args to llvm with the
        // environment variable HL_LLVM_ARGS, e.g. HL_LLVM_ARGS="-print-after-all"
        std::string args = get_env_variable("HL_LLVM_ARGS");
        if (!args.empty()) {
            vector<std::string> arg_vec = split_string(args, " ");
            vector<const char *> c_arg_vec;
            c_arg_vec.push_back("llc");
            for (const std::string &s : arg_vec) {
                if (!s.empty()) {
                    c_arg_vec.push_back(s.c_str());
                }
            }
#if LLVM_VERSION >= 240
            cl::parseCommandLineOptions(get_llvm_library_options(), c_arg_vec, "Halide compiler\n");
#else
            cl::ParseCommandLineOptions((int)(c_arg_vec.size()), &c_arg_vec[0], "Halide compiler\n");
#endif
        }
    });
}

void CodeGen_LLVM::init_builder() {
    internal_assert(module && context);
#if LLVM_VERSION >= 240
    builder = std::make_unique<IRBuilder<>>(*module);
#else
    builder = std::make_unique<IRBuilder<>>(*context);
#endif

    if (any_strict_float) {
        // Default all operations to strict, and relax any non-strict operations
        // when possible. This is better than defaulting to relaxed and making
        // some operations strict, because properties like no-nans are
        // viral. It's no use having a strict comparison that respects nans if
        // the source of the inputs was an op tagged with no-nans.
        set_strict_fp_math();
        // If the target has the strict_float flag, we act as if we're already
        // inside a strict_float intrinsic.
        in_strict_float = target.has_feature(Target::StrictFloat);
    } else {
        // Default all operations to relaxed.
        set_fast_fp_math();
    }
}

void CodeGen_LLVM::init_context() {
    // Branch weights for very likely branches
    llvm::MDBuilder md_builder(*context);
    very_likely_branch = md_builder.createBranchWeights(1 << 30, 0);
    fast_fp_math_md = md_builder.createFPMath(0.0);
    strict_fp_math_md = md_builder.createFPMath(0.0);

    // Define some types
    void_t = llvm::Type::getVoidTy(*context);
    i1_t = llvm::Type::getInt1Ty(*context);
    i8_t = llvm::Type::getInt8Ty(*context);
    i16_t = llvm::Type::getInt16Ty(*context);
    i32_t = llvm::Type::getInt32Ty(*context);
    i64_t = llvm::Type::getInt64Ty(*context);
    f16_t = llvm::Type::getHalfTy(*context);
    f32_t = llvm::Type::getFloatTy(*context);
    f64_t = llvm::Type::getDoubleTy(*context);
    ptr_t = llvm::PointerType::get(*context, 0);

    // Ensure no Value pointers carry over from previous context.
    struct_type_recovery.clear();
}

void CodeGen_LLVM::init_module() {
    init_context();

    // Start with a module containing the initial module for this target.
    module = get_initial_module_for_target(target, context);
    init_builder();

    // Record the runtime's symbols now, before any pipeline functions are
    // emitted, so that runtime-namespace renaming can identify runtime-internal
    // symbols precisely (see apply_runtime_prefixes_prefixes).
    runtime_symbols.clear();
    for (const llvm::Function &f : module->functions()) {
        runtime_symbols.insert(f.getName().str());
    }
    for (const llvm::GlobalVariable &g : module->globals()) {
        runtime_symbols.insert(g.getName().str());
    }
}

namespace {

struct MangledNames {
    string simple_name;
    string extern_name;
    string argv_name;
    string metadata_name;
};

MangledNames get_mangled_names(const std::string &name,
                               LinkageType linkage,
                               NameMangling mangling,
                               const std::vector<LoweredArgument> &args,
                               const Target &target) {
    std::vector<std::string> namespaces;
    MangledNames names;
    names.simple_name = extract_namespaces(name, namespaces);
    names.extern_name = names.simple_name;
    names.argv_name = names.simple_name + "_argv";
    names.metadata_name = names.simple_name + "_metadata";

    if (linkage != LinkageType::Internal &&
        ((mangling == NameMangling::Default &&
          target.has_feature(Target::CPlusPlusMangling)) ||
         mangling == NameMangling::CPlusPlus)) {
        std::vector<ExternFuncArgument> mangle_args;
        for (const auto &arg : args) {
            if (arg.kind == Argument::InputScalar) {
                mangle_args.emplace_back(make_zero(arg.type));
            } else if (arg.kind == Argument::InputBuffer ||
                       arg.kind == Argument::OutputBuffer) {
                mangle_args.emplace_back(Buffer<>());
            }
        }
        names.extern_name = cplusplus_function_mangled_name(names.simple_name, namespaces, type_of<int>(), mangle_args, target);
        halide_handle_cplusplus_type inner_type(halide_cplusplus_type_name(halide_cplusplus_type_name::Simple, "void"), {}, {},
                                                {halide_handle_cplusplus_type::Pointer, halide_handle_cplusplus_type::Pointer});
        Type void_star_star(Handle(&inner_type));
        names.argv_name = cplusplus_function_mangled_name(names.argv_name, namespaces, type_of<int>(), {ExternFuncArgument(make_zero(void_star_star))}, target);
        names.metadata_name = cplusplus_function_mangled_name(names.metadata_name, namespaces, type_of<const struct halide_filter_metadata_t *>(), {}, target);
    }
    return names;
}

MangledNames get_mangled_names(const LoweredFunc &f, const Target &target) {
    return get_mangled_names(f.name, f.linkage, f.name_mangling, f.args, target);
}

}  // namespace

llvm::FunctionType *CodeGen_LLVM::signature_to_type(const ExternSignature &signature) {
    internal_assert(void_t != nullptr && halide_buffer_t_type != nullptr);
    llvm::Type *ret_type =
        signature.is_void_return() ? void_t : llvm_type_of(upgrade_type_for_argument_passing(signature.ret_type()));
    std::vector<llvm::Type *> llvm_arg_types;
    for (const Type &t : signature.arg_types()) {
        if (t == type_of<struct halide_buffer_t *>()) {
            llvm_arg_types.push_back(ptr_t);
        } else {
            llvm_arg_types.push_back(llvm_type_of(upgrade_type_for_argument_passing(t)));
        }
    }

    return llvm::FunctionType::get(ret_type, llvm_arg_types, false);
}

/*static*/
std::unique_ptr<llvm::Module> CodeGen_LLVM::compile_trampolines(
    const Target &target,
    llvm::LLVMContext &context,
    const std::string &suffix,
    const std::vector<std::pair<std::string, ExternSignature>> &externs) {
    std::unique_ptr<CodeGen_LLVM> codegen(new_for_target(target, context));
    codegen->init_codegen("trampolines" + suffix);
    for (const std::pair<std::string, ExternSignature> &e : externs) {
        const std::string &callee_name = e.first;
        const std::string wrapper_name = callee_name + suffix;

        llvm::FunctionType *fn_type = codegen->signature_to_type(e.second);
        // callee might already be present for builtins, e.g. halide_print
        llvm::Function *callee = codegen->module->getFunction(callee_name);
        if (!callee) {
            callee = llvm::Function::Create(fn_type, llvm::Function::ExternalLinkage, callee_name, codegen->module.get());
        }

        std::vector<bool> buffer_args(e.second.arg_types().size());
        size_t index = 0;
        for (const Type &t : e.second.arg_types()) {
            buffer_args[index++] = (t == type_of<struct halide_buffer_t *>());
        }
        codegen->add_argv_wrapper(callee, wrapper_name, /*result_in_argv*/ true, buffer_args);
    }
    return codegen->finish_codegen();
}

void CodeGen_LLVM::apply_target_options(llvm::Module &m) const {
    llvm::LLVMContext &ctx = m.getContext();
    bool enable_bt = target.has_feature(Target::Feature::EnableBacktraces) ||
                     target.has_feature(Target::Feature::Debug);
    m.addModuleFlag(llvm::Module::Warning, "halide_enable_backtraces", enable_bt ? 1 : 0);
    m.addModuleFlag(llvm::Module::Warning, "halide_use_soft_float_abi", use_soft_float_abi() ? 1 : 0);
#if LLVM_VERSION >= 240
    m.addModuleFlag(llvm::Module::Error, "float-abi", MDString::get(ctx, use_soft_float_abi() ? "soft" : "hard"));
#endif
    m.addModuleFlag(llvm::Module::Warning, "halide_mcpu_target", MDString::get(ctx, mcpu_target()));
    m.addModuleFlag(llvm::Module::Warning, "halide_mcpu_tune", MDString::get(ctx, mcpu_tune()));
    m.addModuleFlag(llvm::Module::Warning, "halide_mattrs", MDString::get(ctx, mattrs()));
    m.addModuleFlag(llvm::Module::Warning, "halide_mabi", MDString::get(ctx, mabi()));
    m.addModuleFlag(llvm::Module::Warning, "halide_use_pic", use_pic() ? 1 : 0);
    m.addModuleFlag(llvm::Module::Warning, "halide_use_large_code_model", llvm_large_code_model ? 1 : 0);
    m.addModuleFlag(llvm::Module::Warning, "halide_per_instruction_fast_math_flags", any_strict_float);
    if (effective_vscale != 0) {
        m.addModuleFlag(llvm::Module::Warning, "halide_effective_vscale", effective_vscale);
    }
    if (target.has_feature(Target::ARM64eX1)) {
        m.addModuleFlag(llvm::Module::Warning, "halide_arm64e_x1", 1);
    }
}

void CodeGen_LLVM::init_codegen(const std::string &name) {
    init_module();

    internal_assert(module && context);

    debug(1) << "Target triple of initial module: " << module->getTargetTriple().str() << "\n";

    module->setModuleIdentifier(name);

    // Add some target specific info to the module as metadata.
    apply_target_options(*module);

    // Ensure some types we need are defined
    halide_buffer_t_type = get_llvm_struct_type_by_name(module.get(), "struct.halide_buffer_t");
    internal_assert(halide_buffer_t_type) << "Did not find halide_buffer_t in initial module";

    type_t_type = get_llvm_struct_type_by_name(module.get(), "struct.halide_type_t");
    internal_assert(type_t_type) << "Did not find halide_type_t in initial module";

    dimension_t_type = get_llvm_struct_type_by_name(module.get(), "struct.halide_dimension_t");
    internal_assert(dimension_t_type) << "Did not find halide_dimension_t in initial module";

    metadata_t_type = get_llvm_struct_type_by_name(module.get(), "struct.halide_filter_metadata_t");
    internal_assert(metadata_t_type) << "Did not find halide_filter_metadata_t in initial module";

    argument_t_type = get_llvm_struct_type_by_name(module.get(), "struct.halide_filter_argument_t");
    internal_assert(argument_t_type) << "Did not find halide_filter_argument_t in initial module";

    scalar_value_t_type = get_llvm_struct_type_by_name(module.get(), "struct.halide_scalar_value_t");
    internal_assert(scalar_value_t_type) << "Did not find halide_scalar_value_t in initial module";

    device_interface_t_type = get_llvm_struct_type_by_name(module.get(), "struct.halide_device_interface_t");
    internal_assert(device_interface_t_type) << "Did not find halide_device_interface_t in initial module";

    pseudostack_slot_t_type = get_llvm_struct_type_by_name(module.get(), "struct.halide_pseudostack_slot_t");
    internal_assert(pseudostack_slot_t_type) << "Did not find halide_pseudostack_slot_t in initial module";

    semaphore_t_type = get_llvm_struct_type_by_name(module.get(), "struct.halide_semaphore_t");
    internal_assert(semaphore_t_type) << "Did not find halide_semaphore_t in initial module";
}

void CodeGen_LLVM::set_fast_fp_math() {
    internal_assert(!target.has_feature(Target::StrictFloat))
        << "Setting fast math flags in a module compiled with target flag strict_float\n";
    llvm::FastMathFlags fp_flags;
    fp_flags.clear();
    fp_flags.setNoNaNs();
    fp_flags.setNoInfs();
    fp_flags.setNoSignedZeros();
    // Don't use approximate reciprocals for division. It's too inaccurate even for Halide.
    // fp_flags.setAllowReciprocal();
    // Theoretically, setAllowReassoc could be setUnsafeAlgebra for earlier versions, but that
    // turns on all the flags.
    fp_flags.setAllowReassoc();
    fp_flags.setAllowContract(true);
    fp_flags.setApproxFunc();
    builder->setDefaultFPMathTag(fast_fp_math_md);
    builder->setFastMathFlags(fp_flags);
}

void CodeGen_LLVM::set_strict_fp_math() {
    llvm::FastMathFlags fp_flags;
    fp_flags.clear();
    builder->setDefaultFPMathTag(strict_fp_math_md);
    builder->setFastMathFlags(fp_flags);
}

CodeGen_LLVM::ScopedFastMath::ScopedFastMath(CodeGen_LLVM *codegen)
    : codegen(codegen) {
    if (codegen->any_strict_float && !codegen->in_strict_float) {
        codegen->set_fast_fp_math();
    }
}

CodeGen_LLVM::ScopedFastMath::~ScopedFastMath() {
    if (codegen->any_strict_float) {
        codegen->set_strict_fp_math();
    }
}

namespace {

// Rename the halide runtime symbols in the module according to the
// user-supplied prefixes.
//
// Two families of symbols are renamed:
//
// (a) The halide_-prefixed C ABI (extern "C" functions), replacing the leading
//     "halide_" with the appropriate prefix. Its scope is the function's role:
//       - Export:   a halide_-prefixed *definition* -- a runtime method this
//                   module exports (externally visible in the runtime library).
//       - Import:   a halide_-prefixed *declaration* whose call sites are in the
//                   generated kernel -- a runtime method the kernel imports from
//                   a separately-compiled runtime.
//       - Internal: a halide_-prefixed *declaration* whose call sites are inside
//                   *other runtime methods* -- one runtime method calling
//                   another that is defined in a different compilation unit.
//     Import vs. Internal is decided by who calls the (external) declaration:
//     the pipeline's own entry functions (import) vs. any other defined
//     function, i.e. a runtime method (internal). `pipeline_functions` lists the
//     kernel entry-point symbol names so we can tell them apart.
//
// (b) The runtime's *other* internal symbols -- functions and global variables
//     that carry no "halide_" to replace (the Halide::Runtime::Internal C++
//     symbols, and non-namespaced device-runtime helpers such as
//     `is_compiled_metallib`). These are exactly the symbols present in the
//     runtime-only module (`runtime_symbols`), minus the halide_ C ABI handled
//     in (a). The Internal prefix is *prepended*. This is what keeps two
//     differently-namespaced runtimes from sharing runtime state (and from
//     colliding on externally-linked device-runtime symbols): renaming e.g.
//     `Halide::Runtime::Internal::custom_malloc` gives each runtime its own
//     copy, so their renamed halide_set_*/halide_get_* methods operate on
//     independent state.
//
// The pipeline's own entry points and any libc symbols are left alone. Because
// LLVM call sites and initializers refer to the llvm::GlobalValue object (not
// its name), renaming a symbol automatically updates every in-module reference;
// no separate call-site rewriting is needed.

// Rename a runtime symbol, keeping its COMDAT (if any) in sync. On Windows/COFF
// each weak runtime symbol lives in a COMDAT, and the COFF backend emits
// associative sections (e.g. exception-handling data) and weak-external
// fallbacks that reference the COMDAT's leader by name. Renaming a symbol
// without fixing up its COMDAT leaves a dangling leader ("Associative COMDAT
// symbol '...' does not exist") or, when symbols share a group, a leader that
// no longer matches ("conflicting weak extern definition").
//
// Since every renamed symbol gets a unique name, give each its own fresh COMDAT
// named after that new name; this keeps every leader well-defined and dissolves
// any stale shared/associative grouping from before the rename. On targets that
// strip COMDATs (Mac) getComdat() is null and this is just a setName().
void rename_runtime_symbol(llvm::GlobalValue &g, const std::string &new_name) {
    auto *go = llvm::dyn_cast<llvm::GlobalObject>(&g);
    llvm::Comdat *old_comdat = go ? go->getComdat() : nullptr;

    g.setName(new_name);

    if (old_comdat != nullptr) {
        llvm::Comdat *new_comdat = g.getParent()->getOrInsertComdat(new_name);
        new_comdat->setSelectionKind(old_comdat->getSelectionKind());
        go->setComdat(new_comdat);
    }
}

void apply_runtime_prefixes_prefixes(llvm::Module &module,
                                     const RuntimeNamespaceMap &prefixes,
                                     const std::set<std::string> &pipeline_functions,
                                     const std::set<std::string> &runtime_symbols) {
    if (prefixes.empty()) {
        return;
    }

    const std::string halide_prefix = "halide_";

    auto find_prefix = [&prefixes](RuntimeLinkage v) -> const std::string * {
        auto it = prefixes.find(v);
        return (it != prefixes.end()) ? &it->second : nullptr;
    };
    const std::string *import_prefix = find_prefix(RuntimeLinkage::Import);
    const std::string *export_prefix = find_prefix(RuntimeLinkage::Export);
    const std::string *internal_prefix = find_prefix(RuntimeLinkage::Internal);

    // Is `f` one of the generated kernel's own entry points?
    auto is_kernel_function = [&pipeline_functions](const llvm::Function *f) {
        return f != nullptr &&
               pipeline_functions.count(get_llvm_function_name(*f)) != 0;
    };

    // Does any call site of `f` live inside a function matching `pred`?
    auto called_from = [](llvm::Function &f, const auto &pred) {
        for (llvm::User *u : f.users()) {
            if (auto *inst = llvm::dyn_cast<llvm::Instruction>(u)) {
                if (pred(inst->getFunction())) {
                    return true;
                }
            }
        }
        return false;
    };

    // (a) The halide_-prefixed extern "C" ABI.
    for (llvm::Function &f : module.functions()) {
        const std::string name = get_llvm_function_name(f);
        if (!starts_with(name, halide_prefix)) {
            continue;
        }

        const std::string *prefix = nullptr;
        if (!f.isDeclaration()) {
            // A runtime method defined (and thus exported) by this module.
            prefix = export_prefix;
        } else if (called_from(f, is_kernel_function)) {
            // An external runtime method the generated kernel calls: the kernel
            // "imports" it, and its name must match the runtime it links
            // against, so kernel-import takes precedence over any in-module
            // runtime helper that also happens to call it.
            prefix = import_prefix;
        } else if (called_from(f, [&is_kernel_function](const llvm::Function *c) {
                       return c != nullptr && !c->isDeclaration() && !is_kernel_function(c);
                   })) {
            // An external runtime method called *only* from other runtime
            // methods in this module (never from the kernel).
            prefix = internal_prefix;
        } else {
            // An unused external declaration; treat it as a kernel import.
            prefix = import_prefix;
        }

        if (prefix != nullptr) {
            rename_runtime_symbol(f, *prefix + name.substr(halide_prefix.size()));
        }
    }

    // (a2) halide_-prefixed *global variables*. Some runtime state is exposed
    // with C linkage and a halide_ name (e.g. halide_reference_clock_inited in
    // windows_clock.cpp), so it isn't a function and isn't in the
    // Halide::Runtime::Internal namespace -- it would otherwise be missed by
    // both (a) and (b) and collide across runtimes. Globals are not "called", so
    // the import/internal caller distinction does not apply: a definition is
    // exported; a (rare) external declaration is an import.
    for (llvm::GlobalVariable &g : module.globals()) {
        const std::string name = g.getName().str();
        if (!starts_with(name, halide_prefix)) {
            continue;
        }
        const std::string *prefix = g.isDeclaration() ? import_prefix : export_prefix;
        if (prefix != nullptr) {
            rename_runtime_symbol(g, *prefix + name.substr(halide_prefix.size()));
        }
    }

    // (b) The runtime's other internal symbols: everything that was in the
    // runtime-only module except the halide_ C ABI handled above. Prepend the
    // Internal prefix so each namespaced runtime keeps its own state and does
    // not collide on externally-linked runtime helpers.
    if (internal_prefix != nullptr) {
        auto rename_internal = [&](llvm::GlobalValue &g) {
            const std::string name = g.getName().str();
            // Only rename symbols *defined* by the runtime. Declarations are
            // things the runtime imports from libc etc. (strstr, write, ...) and
            // must keep their real names. Never rename the halide_ C ABI (handled
            // in (a)) or LLVM's own reserved globals.
            if (g.isDeclaration() ||
                runtime_symbols.count(name) == 0 ||
                starts_with(name, halide_prefix) ||
                starts_with(name, "llvm.")) {
                return;
            }
            rename_runtime_symbol(g, *internal_prefix + name);
        };
        for (llvm::Function &f : module.functions()) {
            rename_internal(f);
        }
        for (llvm::GlobalVariable &g : module.globals()) {
            rename_internal(g);
        }
    }
}

// Large constant lookup tables, which hot loops may index unpredictably, need
// care on Apple's arm64 cores (16 KB pages): if more than about 16 cache lines
// of such a table are in use, and they lie within ~1.5 KB of a page boundary
// whose other side has never been touched (e.g. a not-yet-faulted-in page of
// the binary's constant data), the hardware prefetcher keeps triggering
// page-table walks that fail. Failed walks aren't cached, and the resulting
// disruption to prefetching can slow memory-bound loops (e.g. quantized
// matrix-vector products) by up to 20-40%, depending only on where the linker
// happened to put the table. Tables of up to 1 KB were never affected in
// measurements on an M3 Max. A table that crosses a page boundary itself is
// fine, as it touches the pages on both sides.
constexpr size_t lookup_table_page_size = 16384;
constexpr size_t lookup_table_margin = 4096;
constexpr size_t lookup_table_min_size = 1024;

bool places_lookup_tables(const Target &t) {
    return t.arch == Target::ARM && t.bits == 64 && (t.os == Target::MacOS || t.os == Target::IOS);
}

}  // namespace

std::unique_ptr<llvm::Module> CodeGen_LLVM::compile(const Module &input) {
    any_strict_float = input.any_strict_float();

    init_codegen(input.name());

    internal_assert(module && context && builder)
        << "The CodeGen_LLVM subclass should have made an initial module before calling CodeGen_LLVM::compile\n";

    user_assert(!(target.has_feature(Target::DebugSymbols) && target.has_feature(Target::DebugSymbolsConceptual)))
        << "The debug info of " << input.name() << " can point into the stmt (debug_symbols) "
        << "or into the conceptual stmt (debug_symbols_conceptual), but not both.\n";
    if (debug_source || target.has_feature(Target::DebugSymbols) || target.has_feature(Target::DebugSymbolsConceptual)) {
        init_debug_info(debug_source, input, target.has_feature(Target::DebugSymbolsConceptual));
    }

    // Generate the code for this module.
    debug(1) << "Generating llvm bitcode...\n";
    place_lookup_tables(input);
    for (const auto &b : input.buffers()) {
        compile_buffer(b);
    }
    placed_lookup_tables.clear();

    vector<MangledNames> function_names;
    auto export_from_windows_dll = [&](llvm::Function *f) {
        if (target.os == Target::Windows) {
            f->setDLLStorageClass(llvm::GlobalValue::DLLExportStorageClass);
        }
    };

    // Declare all functions
    for (const auto &f : input.functions()) {
        const auto names = get_mangled_names(f, get_target());
        function_names.push_back(names);

        // Deduce the types of the arguments to our function
        vector<llvm::Type *> arg_types(f.args.size());
        for (size_t i = 0; i < f.args.size(); i++) {
            if (f.args[i].is_buffer()) {
                arg_types[i] = ptr_t;
            } else {
                arg_types[i] = llvm_type_of(upgrade_type_for_argument_passing(f.args[i].type));
            }
        }
        FunctionType *func_t = FunctionType::get(i32_t, arg_types, false);
        function = llvm::Function::Create(func_t, llvm_linkage(f.linkage), names.extern_name, module.get());
        set_function_attributes_from_halide_target_options(*function);
        if (f.linkage != LinkageType::Internal) {
            export_from_windows_dll(function);
        }

        // Mark the buffer args as no alias and save indication for add_argv_wrapper if needed
        std::vector<bool> buffer_args(f.args.size());
        for (size_t i = 0; i < f.args.size(); i++) {
            bool is_buffer = f.args[i].is_buffer();
            buffer_args[i] = is_buffer;
            if (is_buffer) {
                function->addParamAttr(i, Attribute::NoAlias);
            }
        }

        // sym_push helpfully calls setName, which we don't want
        symbol_table.push("::" + f.name, function);

        // If the Func is externally visible, also create the argv wrapper and metadata.
        // (useful for calling from JIT and other machine interfaces).
        if (f.linkage == LinkageType::ExternalPlusArgv || f.linkage == LinkageType::ExternalPlusMetadata) {
            export_from_windows_dll(add_argv_wrapper(function, names.argv_name, false, buffer_args));
            if (f.linkage == LinkageType::ExternalPlusMetadata) {
                export_from_windows_dll(embed_metadata_getter(
                    names.metadata_name, names.simple_name, f.args, input.get_metadata_name_map()));
            }
        }

        // Workaround for https://github.com/halide/Halide/issues/635:
        // For historical reasons, Halide-generated AOT code
        // defines user_context as `void const*`, but expects all
        // define_extern code with user_context usage to use `void *`. This
        // usually isn't an issue, but if both the caller and callee of the
        // pass a user_context, *and* c_plus_plus_name_mangling is enabled,
        // we get link errors because of this dichotomy. Fixing this
        // "correctly" (ie so that everything always uses identical types for
        // user_context in all cases) will require a *lot* of downstream
        // churn (see https://github.com/halide/Halide/issues/7298),
        // so this is a workaround: Add a wrapper with `void*`
        // ucon -> `void const*` ucon. In most cases this will be ignored
        // (and probably dead-stripped), but in these cases it's critical.
        //
        // (Note that we don't check to see if c_plus_plus_name_mangling is
        // enabled, since that would have to be done on the caller side, and
        // this is purely a callee-side fix.)
        if (f.linkage != LinkageType::Internal &&
            target.has_feature(Target::CPlusPlusMangling) &&
            target.has_feature(Target::UserContext)) {

            int wrapper_ucon_index = -1;
            auto wrapper_args = f.args;               // make a copy
            auto wrapper_llvm_arg_types = arg_types;  // make a copy
            for (int i = 0; i < (int)wrapper_args.size(); i++) {
                if (wrapper_args[i].name == "__user_context" && wrapper_args[i].type == type_of<void const *>()) {
                    // Update the type of the user_context argument to be void* rather than void const*
                    wrapper_args[i].type = type_of<void *>();
                    wrapper_llvm_arg_types[i] = llvm_type_of(upgrade_type_for_argument_passing(wrapper_args[i].type));
                    wrapper_ucon_index = i;
                }
            }
            if (wrapper_ucon_index >= 0) {
                const auto wrapper_names = get_mangled_names(f.name, f.linkage, f.name_mangling, wrapper_args, target);

                FunctionType *wrapper_func_t = FunctionType::get(i32_t, wrapper_llvm_arg_types, false);
                llvm::Function *wrapper_func = llvm::Function::Create(wrapper_func_t,
                                                                      llvm::GlobalValue::ExternalLinkage,
                                                                      wrapper_names.extern_name,
                                                                      module.get());
                set_function_attributes_from_halide_target_options(*wrapper_func);
                export_from_windows_dll(wrapper_func);
                llvm::BasicBlock *wrapper_block = llvm::BasicBlock::Create(module->getContext(), "entry", wrapper_func);
                builder->SetInsertPoint(wrapper_block);

                std::vector<llvm::Value *> wrapper_call_args;
                for (auto &arg : wrapper_func->args()) {
                    wrapper_call_args.push_back(&arg);
                }

                llvm::CallInst *wrapper_result = builder->CreateCall(function, wrapper_call_args);
                // This call should never inline
                wrapper_result->setIsNoInline();
                builder->CreateRet(wrapper_result);
                internal_assert(!verifyFunction(*wrapper_func, &llvm::errs()));
            }
        }
    }
    // Define all functions
    int idx = 0;
    for (const auto &f : input.functions()) {
        if (debug_info) {
            debug_info->set_function(idx, f);
        }
        const auto &names = function_names[idx++];

        run_with_large_stack([&]() {
            compile_func(f, names.simple_name, names.extern_name);
        });
    }

    debug(2) << "llvm::Module pointer: " << module.get() << "\n";

    // Rename halide_-prefixed runtime symbols if the user requested a runtime
    // namespace. Done here (after all functions are declared/defined but before
    // optimization) so that both linked-in runtime definitions and any external
    // runtime declarations are covered in one pass. The set of pipeline entry
    // points lets us tell "import" (kernel-called) from "internal"
    // (runtime-called) declarations.
    std::set<std::string> pipeline_functions;
    for (const auto &names : function_names) {
        pipeline_functions.insert(names.extern_name);
        pipeline_functions.insert(names.argv_name);
        pipeline_functions.insert(names.metadata_name);
    }
    apply_runtime_prefixes_prefixes(*module, input.get_runtime_prefixes_map(), pipeline_functions, runtime_symbols);

    return finish_codegen();
}

std::unique_ptr<llvm::Module> CodeGen_LLVM::finish_codegen() {
    llvm::for_each(*module, set_function_attributes_from_halide_target_options);

    finalize_debug_info();

    // Verify the module is ok
    internal_assert(!verifyModule(*module, &llvm::errs()));
    debug(2) << "Done generating llvm bitcode\n";

    // Optimize
    CodeGen_LLVM::optimize_module();

    apply_arm64e_pointer_authentication(*module, target);

    if (target.has_feature(Target::EmbedBitcode)) {
        std::string halide_command = "halide target=" + target.to_string();
        embed_bitcode(module.get(), halide_command);
    }

    // Disown the module and return it.
    return std::move(module);
}

void CodeGen_LLVM::begin_func(LinkageType linkage, const std::string &name,
                              const std::string &extern_name, const std::vector<LoweredArgument> &args) {
    current_function_args = args;
    function = module->getFunction(extern_name);
    if (!function) {
        internal_assert(function) << "Could not find a function of name " << extern_name << " in module\n";
    }

    debug(1) << "Generating llvm bitcode prolog for function " << name << "...\n";

    if (debug_info && debug_info->function) {
        std::vector<std::pair<bool, Type>> arg_types;
        arg_types.reserve(args.size());
        for (const auto &arg : args) {
            arg_types.emplace_back(arg.is_buffer(), arg.type);
        }
        const Type return_type = Int(32);
        begin_debug_function(name, extern_name, nullptr, &return_type, arg_types);
    }

    // Null out the destructor block.
    destructor_block = nullptr;

    // Make the initial basic block
    BasicBlock *block = BasicBlock::Create(*context, "entry", function);
    builder->SetInsertPoint(block);

    // Put the arguments in the symbol table
    {
        size_t i = 0;
        for (auto &arg : function->args()) {
            if (args[i].is_buffer()) {
                sym_push(args[i].name + ".buffer", &arg);
            } else {
                Type passed_type = upgrade_type_for_argument_passing(args[i].type);
                if (args[i].type != passed_type) {
                    llvm::Value *a = builder->CreateBitCast(&arg, llvm_type_of(args[i].type));
                    sym_push(args[i].name, a);
                } else {
                    sym_push(args[i].name, &arg);
                }
            }

            i++;
        }
    }

    for (size_t i = 0; i < args.size(); i++) {
        if (args[i].is_buffer()) {
            add_debug_variable(args[i].name + ".buffer", Handle(), sym_get(args[i].name + ".buffer"), i + 1);
        } else {
            add_debug_variable(args[i].name, args[i].type, sym_get(args[i].name), i + 1);
        }
    }
}

void CodeGen_LLVM::end_func(const std::vector<LoweredArgument> &args) {
    return_with_error_code(ConstantInt::get(i32_t, 0));

    // Remove the arguments from the symbol table
    for (const auto &arg : args) {
        if (arg.is_buffer()) {
            sym_pop(arg.name + ".buffer");
        } else {
            sym_pop(arg.name);
        }
    }

    end_debug_function();

    bool valid = !verifyFunction(*function, &llvm::errs());
    if (!valid) {
        function->print(dbgs());
    }
    internal_assert(valid) << "Generated function does not pass LLVM's verifyFunction.\n";

    current_function_args.clear();
}

void CodeGen_LLVM::init_debug_info(const StmtSourceMap *source, const Module &input, bool conceptual) {
    debug_info = DebugInfo::make(*module, input, target, source, conceptual,
                                 halide_buffer_t_type, type_t_type, dimension_t_type);
}

void CodeGen_LLVM::begin_debug_function(const std::string &name, const std::string &linkage_name,
                                        const IRNode *node, const Type *return_type,
                                        const std::vector<std::pair<bool, Type>> &args) {
    if (!debug_info) {
        return;
    }
    DebugInfo &d = *debug_info;
    uint32_t line = 0, column = 1, start = 0;
    if (node) {
        const StmtSourceMap::Location *l = d.source->find(node, 0);
        if (!l) {
            return;
        }
        line = l->line;
        column = l->column;
        start = l->start;
    } else if (d.function) {
        line = d.function->line;
        column = d.function->column;
        start = d.function->start;
    } else {
        return;
    }
    std::vector<Metadata *> signature{return_type ? d.type_of(*return_type) : nullptr};
    for (const auto &[is_buffer, type] : args) {
        signature.push_back(is_buffer ? d.buffer_ptr_type : d.type_of(type));
    }
    // A combination of flags is not one of the enumerators.
    const auto sp_flags = static_cast<DISubprogram::DISPFlags>(  // NOLINT(clang-analyzer-optin.core.EnumCastOutOfRange)
        +DISubprogram::SPFlagDefinition | +DISubprogram::SPFlagOptimized);
    DISubprogram *subprogram = d.builder->createFunction(
        d.file, name, linkage_name, d.file, line,
        d.builder->createSubroutineType(d.builder->getOrCreateTypeArray(signature)),
        line, DINode::FlagPrototyped, sp_flags);
    function->setSubprogram(subprogram);
    d.scope = subprogram;
    d.location = DILocation::get(*context, line, column, subprogram);
    d.location_start = start;
    builder->SetCurrentDebugLocation(d.location);
}

void CodeGen_LLVM::end_debug_function() {
    if (debug_info && debug_info->scope) {
        debug_info->builder->finalizeSubprogram(function->getSubprogram());
        debug_info->function.reset();
        debug_info->scope = nullptr;
        debug_info->location = nullptr;
        builder->SetCurrentDebugLocation(DebugLoc());
    }
}

void CodeGen_LLVM::finalize_debug_info() {
    if (debug_info) {
        debug_info->builder->finalize();
        debug_info.reset();
    }
}

void CodeGen_LLVM::compile_func(const LoweredFunc &f, const std::string &simple_name,
                                const std::string &extern_name) {
    // Generate the function declaration and argument unpacking code.
    begin_func(f.linkage, simple_name, extern_name, f.args);

    // If building with MSAN, ensure that calls to halide_msan_annotate_buffer_is_initialized()
    // happen for every output buffer if the function succeeds.
    if (f.linkage != LinkageType::Internal &&
        target.has_feature(Target::MSAN)) {
        llvm::Function *annotate_buffer_fn =
            module->getFunction("halide_msan_annotate_buffer_is_initialized_as_destructor");
        internal_assert(annotate_buffer_fn)
            << "Could not find halide_msan_annotate_buffer_is_initialized_as_destructor in module\n";
        annotate_buffer_fn->addParamAttr(0, Attribute::NoAlias);
        for (const auto &arg : f.args) {
            if (arg.kind == Argument::OutputBuffer) {
                register_destructor(annotate_buffer_fn, sym_get(arg.name + ".buffer"), OnSuccess);
            }
        }
    }

    // Generate the function body.
    debug(1) << "Generating llvm bitcode for function " << f.name << "...\n";
    codegen(f.body);

    // Show one time warning and clear it.
    for (auto it = onetime_warnings.begin(); it != onetime_warnings.end(); it = onetime_warnings.erase(it)) {
        user_warning << "In function " << f.name << ", " << it->second;
    }

    // Clean up and return.
    end_func(f.args);
}

// Given a range of iterators of constant ints, get a corresponding vector of llvm::Constant.
template<typename It>
std::vector<llvm::Constant *> get_constants(llvm::Type *t, It begin, It end) {
    std::vector<llvm::Constant *> ret;
    for (It i = begin; i != end; i++) {
        ret.push_back(ConstantInt::get(t, *i));
    }
    return ret;
}

BasicBlock *CodeGen_LLVM::get_destructor_block() {
    if (!destructor_block) {
        // Create it if it doesn't exist.
        IRBuilderBase::InsertPointGuard insert_point_guard(*builder);
        destructor_block = BasicBlock::Create(*context, "destructor_block", function);
        builder->SetInsertPoint(destructor_block);
        // The first instruction in the destructor block is a phi node
        // that collects the error code.
        PHINode *error_code = builder->CreatePHI(i32_t, 0);

        // Calls to destructors will get inserted here.

        // The last instruction is the return op that returns it.
        builder->CreateRet(error_code);
    }
    internal_assert(destructor_block->getParent() == function);
    return destructor_block;
}

Value *CodeGen_LLVM::register_destructor(llvm::Function *destructor_fn, Value *obj, DestructorType when) {

    // Create a null-initialized stack slot to track this object
    llvm::Type *void_ptr = ptr_t;
    llvm::Value *stack_slot = create_alloca_at_entry(void_ptr, 1, true);

    // Put it in the stack slot
    builder->CreateStore(obj, stack_slot);

    // Passing the constant null as the object means the destructor
    // will never get called.
    {
        llvm::Constant *c = dyn_cast<llvm::Constant>(obj);
        if (c && c->isNullValue()) {
            internal_error << "Destructors must take a non-null object\n";
        }
    }

    // Switch to the destructor block, and add code that cleans up
    // this object if the contents of the stack slot is not nullptr.
    IRBuilderBase::InsertPointGuard insert_point_guard(*builder);
    BasicBlock *dtors = get_destructor_block();

    builder->SetInsertPoint(dtors->getFirstNonPHIIt());

    PHINode *error_code = dyn_cast<PHINode>(dtors->begin());
    internal_assert(error_code) << "The destructor block is supposed to start with a phi node\n";

    llvm::Value *should_call = nullptr;
    switch (when) {
    case Always:
        should_call = ConstantInt::get(i1_t, 1);
        break;
    case OnError:
        should_call = builder->CreateIsNotNull(error_code);
        break;
    case OnSuccess:
        should_call = builder->CreateIsNull(error_code);
        break;
    }
    llvm::Function *call_destructor = module->getFunction("call_destructor");
    internal_assert(call_destructor);
    internal_assert(destructor_fn);
    internal_assert(should_call);
    Value *args[] = {get_user_context(), destructor_fn, stack_slot, should_call};
    builder->CreateCall(call_destructor, args);

    // Return the stack slot so that it's possible to cleanup the object early.
    return stack_slot;
}

void CodeGen_LLVM::trigger_destructor(llvm::Function *destructor_fn, Value *stack_slot) {
    llvm::Function *call_destructor = module->getFunction("call_destructor");
    internal_assert(call_destructor);
    internal_assert(destructor_fn);
    Value *should_call = ConstantInt::get(i1_t, 1);
    Value *args[] = {get_user_context(), destructor_fn, stack_slot, should_call};
    builder->CreateCall(call_destructor, args);
}

void CodeGen_LLVM::compile_buffer(const Buffer<> &buf) {
    // Embed the buffer declaration as a global.
    internal_assert(buf.defined());

    user_assert(buf.data())
        << "Can't embed buffer " << buf.name() << " because it has a null host pointer.\n";
    user_assert(!buf.device_dirty())
        << "Can't embed Image \"" << buf.name() << "\""
        << " because it has a dirty device pointer\n";

    // The ABI halide_type_t is a scalar element type: {code, bits, info}.
    // A buffer's element type is always scalar, and the wire struct does not
    // carry lanes (the third field is now kind-specific info and must be zero).
    internal_assert(buf.type().lanes() == 1)
        << "Embedded buffer " << buf.name()
        << " has a non-scalar element type with " << buf.type().lanes() << " lanes.\n";
    Constant *type_fields[] = {
        ConstantInt::get(i8_t, buf.type().code()),
        ConstantInt::get(i8_t, buf.type().bits()),
        ConstantInt::get(i16_t, buf.type().to_abi().info)};  // struct byte size, else 0

    Constant *shape = nullptr;
    if (buf.dimensions()) {
        size_t shape_size = buf.dimensions() * sizeof(halide_dimension_t);
        vector<char> shape_blob((char *)buf.raw_buffer()->dim, (char *)buf.raw_buffer()->dim + shape_size);
        shape = create_binary_blob(shape_blob, buf.name() + ".shape");
    } else {
        shape = ConstantPointerNull::get(ptr_t);
    }

    // For now, we assume buffers that aren't scalar are constant,
    // while scalars can be mutated. This accommodates all our existing
    // use cases, which is that all buffers are constant, except those
    // used to store stateful module information in offloading runtimes.
    bool constant = buf.dimensions() != 0;

    Constant *host = nullptr;
    if (auto it = placed_lookup_tables.find(buf.name()); it != placed_lookup_tables.end()) {
        host = it->second;
    } else {
        vector<char> data_blob((const char *)buf.data(), (const char *)buf.data() + buf.size_in_bytes());
        host = create_binary_blob(data_blob, buf.name() + ".data", constant);
    }

    Constant *fields[] = {
        ConstantInt::get(i64_t, 0),                              // device
        ConstantPointerNull::get(ptr_t),                         // device_interface
        host,                                                    // host
        ConstantInt::get(i64_t, halide_buffer_flag_host_dirty),  // flags
        ConstantStruct::get(type_t_type, type_fields),           // type
        ConstantInt::get(i32_t, buf.dimensions()),               // dimensions
        shape,                                                   // dim
        ConstantPointerNull::get(ptr_t),                         // padding
    };
    Constant *buffer_struct = ConstantStruct::get(halide_buffer_t_type, fields);

    // Embed the halide_buffer_t and make it point to the data array.
    GlobalVariable *global = new GlobalVariable(*module, halide_buffer_t_type,
                                                false, GlobalValue::PrivateLinkage,
                                                nullptr, buf.name() + ".buffer");
    global->setInitializer(buffer_struct);

    // Finally, dump it in the symbol table
    sym_push(buf.name() + ".buffer", global);
}

Constant *CodeGen_LLVM::embed_constant_scalar_value_t(const Expr &e) {
    if (!e.defined()) {
        return Constant::getNullValue(ptr_t);
    }

    internal_assert(!e.type().is_handle()) << "Should never see Handle types here.";

    llvm::Value *val = codegen(e);
    llvm::Constant *constant = dyn_cast<llvm::Constant>(val);
    internal_assert(constant);

    // Verify that the size of the LLVM value is the size we expected.
    internal_assert((uint64_t)constant->getType()->getPrimitiveSizeInBits() == (uint64_t)e.type().bits());

    // It's important that we allocate a full scalar_value_t_type here,
    // even if the type of the value is smaller; downstream consumers should
    // be able to correctly load an entire scalar_value_t_type regardless of its
    // type, and if we emit just (say) a uint8 value here, the pointer may be
    // misaligned and/or the storage after may be unmapped. LLVM doesn't support
    // unions directly, so we'll fake it by making a constant array of the elements
    // we need, setting the first to the constant we want, and setting the rest
    // to all-zeros. (This happens to work because sizeof(halide_scalar_value_t) is evenly
    // divisible by sizeof(any-union-field.)

    const size_t value_size = e.type().bytes();
    internal_assert(value_size > 0 && value_size <= sizeof(halide_scalar_value_t));

    const size_t array_size = sizeof(halide_scalar_value_t) / value_size;
    internal_assert(array_size * value_size == sizeof(halide_scalar_value_t));

    vector<Constant *> array_entries(array_size, Constant::getNullValue(constant->getType()));
    array_entries[0] = constant;

    llvm::ArrayType *array_type = ArrayType::get(constant->getType(), array_size);
    GlobalVariable *storage = new GlobalVariable(
        *module,
        array_type,
        /*isConstant*/ true,
        GlobalValue::PrivateLinkage,
        ConstantArray::get(array_type, array_entries));

    // Ensure that the storage is aligned for halide_scalar_value_t
    storage->setAlignment(llvm::Align((int)sizeof(halide_scalar_value_t)));

    return storage;
}

Constant *CodeGen_LLVM::embed_constant_expr(Expr e, llvm::Type *t) {
    internal_assert(t != scalar_value_t_type);

    if (!e.defined()) {
        return Constant::getNullValue(ptr_t);
    }

    internal_assert(!e.type().is_handle()) << "Should never see Handle types here.";
    if (!is_const(e)) {
        e = simplify(e);
        internal_assert(is_const(e)) << "Should only see constant values for estimates.";
    }

    llvm::Value *val = codegen(e);
    llvm::Constant *constant = dyn_cast<llvm::Constant>(val);
    internal_assert(constant);

    GlobalVariable *storage = new GlobalVariable(
        *module,
        constant->getType(),
        /*isConstant*/ true,
        GlobalValue::PrivateLinkage,
        constant);

    return storage;
}

// Make a wrapper to call the function with an array of pointer
// args. This is easier for the JIT to call than a function with an
// unknown (at compile time) argument list. If result_in_argv is false,
// the internal function result is returned as the wrapper function
// result; if result_in_argv is true, the internal function result
// is stored as the last item in the argv list (which must be one
// longer than the number of arguments), and the wrapper's actual
// return type is always 'void'.
llvm::Function *CodeGen_LLVM::add_argv_wrapper(llvm::Function *fn,
                                               const std::string &name,
                                               bool result_in_argv,
                                               std::vector<bool> &arg_is_buffer) {
    llvm::Type *wrapper_result_type = result_in_argv ? void_t : i32_t;
    llvm::Type *wrapper_args_t[] = {ptr_t};
    llvm::FunctionType *wrapper_func_t = llvm::FunctionType::get(wrapper_result_type, wrapper_args_t, false);
    llvm::Function *wrapper_func = llvm::Function::Create(wrapper_func_t, llvm::GlobalValue::ExternalLinkage, name, module.get());
    llvm::BasicBlock *wrapper_block = llvm::BasicBlock::Create(module->getContext(), "entry", wrapper_func);
    builder->SetInsertPoint(wrapper_block);

    llvm::Value *arg_array = iterator_to_pointer(wrapper_func->arg_begin());
    std::vector<llvm::Value *> wrapper_args;
    for (llvm::Function::arg_iterator i = fn->arg_begin(); i != fn->arg_end(); i++) {
        // Get the address of the nth argument
        llvm::Value *ptr = CreateConstGEP1_32(builder.get(), ptr_t,
                                              arg_array, wrapper_args.size());
        ptr = builder->CreateLoad(ptr_t, ptr);
        if (arg_is_buffer[i->getArgNo()]) {
            wrapper_args.push_back(ptr);
        } else {
            wrapper_args.push_back(builder->CreateLoad(i->getType(), ptr));
        }
    }
    debug(4) << "Creating call from wrapper to actual function\n";
    llvm::CallInst *result = builder->CreateCall(fn, wrapper_args);
    // This call should never inline
    result->setIsNoInline();

    if (result_in_argv) {
        llvm::Value *result_in_argv_ptr = CreateConstGEP1_32(builder.get(), ptr_t,
                                                             arg_array, wrapper_args.size());
        if (fn->getReturnType() != void_t) {
            result_in_argv_ptr = builder->CreateLoad(ptr_t, result_in_argv_ptr);
            builder->CreateStore(result, result_in_argv_ptr);
        }
        builder->CreateRetVoid();
    } else {
        // We could probably support other types as return values,
        // but int32 results are all that have actually been tested.
        internal_assert(fn->getReturnType() == i32_t);
        builder->CreateRet(result);
    }
    internal_assert(!verifyFunction(*wrapper_func, &llvm::errs()));
    return wrapper_func;
}

llvm::Function *CodeGen_LLVM::embed_metadata_getter(const std::string &metadata_name,
                                                    const std::string &function_name, const std::vector<LoweredArgument> &args,
                                                    const MetadataNameMap &metadata_name_map) {
    const int num_args = (int)args.size();

    auto map_string = [&metadata_name_map](const std::string &from) -> std::string {
        auto it = metadata_name_map.find(from);
        return it == metadata_name_map.end() ? from : it->second;
    };

    vector<Constant *> arguments_array_entries;
    for (int arg = 0; arg < num_args; ++arg) {

        llvm::StructType *type_t_type = get_llvm_struct_type_by_name(module.get(), "struct.halide_type_t");
        internal_assert(type_t_type) << "Did not find halide_type_t in module.\n";

        Constant *type_fields[] = {
            ConstantInt::get(i8_t, args[arg].type.code()),
            ConstantInt::get(i8_t, args[arg].type.bits()),
            ConstantInt::get(i16_t, args[arg].type.to_abi().info)};  // struct byte size, else 0
        Constant *type = ConstantStruct::get(type_t_type, type_fields);

        auto argument_estimates = args[arg].argument_estimates;
        if (args[arg].type.is_handle()) {
            // Handle values are always emitted into metadata as "undefined", regardless of
            // what sort of Expr is provided.
            argument_estimates = ArgumentEstimates{};
        }

        Constant *buffer_estimates_array_ptr;
        if (args[arg].is_buffer() && !argument_estimates.buffer_estimates.empty()) {
            internal_assert((int)argument_estimates.buffer_estimates.size() == args[arg].dimensions);
            vector<Constant *> buffer_estimates_array_entries;
            for (const auto &be : argument_estimates.buffer_estimates) {
                Expr min = be.min;
                if (min.defined()) {
                    min = cast<int64_t>(min);
                }
                Expr extent = be.extent;
                if (extent.defined()) {
                    extent = cast<int64_t>(extent);
                }
                buffer_estimates_array_entries.push_back(embed_constant_expr(min, i64_t));
                buffer_estimates_array_entries.push_back(embed_constant_expr(extent, i64_t));
            }

            llvm::ArrayType *buffer_estimates_array = ArrayType::get(ptr_t, buffer_estimates_array_entries.size());
            GlobalVariable *buffer_estimates_array_storage = new GlobalVariable(
                *module,
                buffer_estimates_array,
                /*isConstant*/ true,
                GlobalValue::PrivateLinkage,
                ConstantArray::get(buffer_estimates_array, buffer_estimates_array_entries));

            buffer_estimates_array_ptr = buffer_estimates_array_storage;
        } else {
            buffer_estimates_array_ptr = Constant::getNullValue(ptr_t);
        }

        Constant *argument_fields[] = {
            create_string_constant(map_string(args[arg].name)),
            ConstantInt::get(i32_t, args[arg].kind),
            ConstantInt::get(i32_t, args[arg].dimensions),
            type,
            embed_constant_scalar_value_t(argument_estimates.scalar_def),
            embed_constant_scalar_value_t(argument_estimates.scalar_min),
            embed_constant_scalar_value_t(argument_estimates.scalar_max),
            embed_constant_scalar_value_t(argument_estimates.scalar_estimate),
            buffer_estimates_array_ptr};
        arguments_array_entries.push_back(ConstantStruct::get(argument_t_type, argument_fields));
    }
    llvm::ArrayType *arguments_array = ArrayType::get(argument_t_type, num_args);
    GlobalVariable *arguments_array_storage = new GlobalVariable(
        *module,
        arguments_array,
        /*isConstant*/ true,
        GlobalValue::PrivateLinkage,
        ConstantArray::get(arguments_array, arguments_array_entries));

    Constant *version = ConstantInt::get(i32_t, halide_filter_metadata_t::VERSION);

    Constant *metadata_fields[] = {
        /* version */ version,
        /* num_arguments */ ConstantInt::get(i32_t, num_args),
        /* arguments */ arguments_array_storage,
        /* target */ create_string_constant(target.to_string()),
        /* name */ create_string_constant(function_name)};

    GlobalVariable *metadata_storage = new GlobalVariable(
        *module,
        metadata_t_type,
        /*isConstant*/ true,
        GlobalValue::PrivateLinkage,
        ConstantStruct::get(metadata_t_type, metadata_fields),
        metadata_name + "_storage");

    llvm::FunctionType *func_t = llvm::FunctionType::get(ptr_t, false);
    llvm::Function *metadata_getter = llvm::Function::Create(func_t, llvm::GlobalValue::ExternalLinkage, metadata_name, module.get());
    llvm::BasicBlock *block = llvm::BasicBlock::Create(module->getContext(), "entry", metadata_getter);
    builder->SetInsertPoint(block);
    builder->CreateRet(metadata_storage);
    internal_assert(!verifyFunction(*metadata_getter, &llvm::errs()));

    return metadata_getter;
}

llvm::Type *CodeGen_LLVM::llvm_type_of(const Type &t) const {
    return llvm_type_of(context, t, effective_vscale);
}

namespace {

bool should_sanitize_thread(const llvm::Function &function) {
    // Do not annotate any of Halide's low-level synchronization code as it has
    // tsan interface calls to mark its behavior and is much faster if
    // it is not analyzed instruction by instruction.
    return !(function.getName().starts_with("_ZN6Halide7Runtime8Internal15Synchronization") ||
             // TODO: this is a benign data race that re-initializes the detected features;
             // we should really fix it properly inside the implementation, rather than disabling
             // it here as a band-aid.
             function.getName().starts_with("halide_default_can_use_target_features") ||
             function.getName().starts_with("halide_mutex_") ||
             function.getName().starts_with("halide_cond_"));
}

}  // namespace

void CodeGen_LLVM::instrument_module_for_tsan(llvm::Module &module) {
    for (auto &function : module) {
        if (should_sanitize_thread(function)) {
            function.addFnAttr(Attribute::SanitizeThread);
        }
    }

#if LLVM_VERSION >= 240
    llvm::PassBuilder pb(module.getContext());
#else
    llvm::PassBuilder pb;
#endif
    llvm::LoopAnalysisManager lam;
    llvm::FunctionAnalysisManager fam;
    llvm::CGSCCAnalysisManager cgam;
    llvm::ModuleAnalysisManager mam;
    pb.registerModuleAnalyses(mam);
    pb.registerCGSCCAnalyses(cgam);
    pb.registerFunctionAnalyses(fam);
    pb.registerLoopAnalyses(lam);
    pb.crossRegisterProxies(lam, fam, cgam, mam);

    ModulePassManager mpm;
    mpm.addPass(createModuleToFunctionPassAdaptor(ThreadSanitizerPass()));
    mpm.run(module, mam);

    if (llvm::verifyModule(module, &errs())) {
        report_fatal_error("ThreadSanitizer instrumentation resulted in an invalid module\n");
    }
}

void CodeGen_LLVM::optimize_module() {
    debug(3) << "Optimizing module\n";

    debug(3) << [&] {
        module->print(dbgs(), nullptr, false, true);
        return "";
    }();

    std::unique_ptr<TargetMachine> tm = make_target_machine(*module);

    const bool do_loop_opt = get_target().has_feature(Target::EnableLLVMLoopOpt);

    PipelineTuningOptions pto;
    pto.LoopInterleaving = do_loop_opt;
    pto.LoopVectorization = do_loop_opt;
    pto.SLPVectorization = true;
    pto.LoopUnrolling = do_loop_opt;
    // Clear ScEv info for all loops. Certain Halide applications spend a very
    // long time compiling in forgetLoop, and prefer to forget everything
    // and rebuild SCEV (aka "Scalar Evolution") from scratch.
    // Sample difference in compile time reduction at the time of this change was
    // 21.04 -> 14.78 using current ToT release build. (See also https://reviews.llvm.org/rL358304)
    pto.ForgetAllSCEVInLoopUnroll = true;

    PassInstrumentationCallbacks pic;
    if (get_target().arch == Target::ARM) {
        // VectorCombine narrows casts across the shuffles Halide uses to
        // split and concatenate native vectors, producing illegal types
        // that lower poorly on ARM (e.g. widening multiplies of uint8 by
        // uint16). On ARM it otherwise buys little.
        pic.registerShouldRunOptionalPassCallback([](StringRef name, const auto &) {
            return name != "VectorCombinePass";
        });
    }

#if LLVM_VERSION >= 240
    llvm::PassBuilder pb(module->getContext(), tm.get(), pto, std::nullopt, &pic);
#else
    llvm::PassBuilder pb(tm.get(), pto, std::nullopt, &pic);
#endif

    // These analysis managers have to be declared in this order.
    llvm::LoopAnalysisManager lam;
    llvm::FunctionAnalysisManager fam;
    llvm::CGSCCAnalysisManager cgam;
    llvm::ModuleAnalysisManager mam;

    // Register all the basic analyses with the managers.
    pb.registerModuleAnalyses(mam);
    pb.registerCGSCCAnalyses(cgam);
    pb.registerFunctionAnalyses(fam);
    pb.registerLoopAnalyses(lam);
    pb.crossRegisterProxies(lam, fam, cgam, mam);
    ModulePassManager mpm;

    using OptimizationLevel = llvm::OptimizationLevel;
    OptimizationLevel level = OptimizationLevel::O3;

    if (tm->isPositionIndependent()) {
        // Add a pass that converts lookup tables to relative lookup tables to make them PIC-friendly.
        // See https://bugs.llvm.org/show_bug.cgi?id=45244
        pb.registerOptimizerLastEPCallback(
            [&](ModulePassManager &mpm, OptimizationLevel, ThinOrFullLTOPhase) {
                mpm.addPass(RelLookupTableConverterPass());
            });
    }

    if (get_target().has_feature(Target::SanitizerCoverage)) {
        pb.registerOptimizerLastEPCallback(
            [&](ModulePassManager &mpm, OptimizationLevel, ThinOrFullLTOPhase) {
                SanitizerCoverageOptions sanitizercoverage_options;
                // Mirror what -fsanitize=fuzzer-no-link would enable.
                // See https://github.com/halide/Halide/issues/6528
                sanitizercoverage_options.CoverageType = SanitizerCoverageOptions::SCK_Edge;
                sanitizercoverage_options.IndirectCalls = true;
                sanitizercoverage_options.TraceCmp = true;
                sanitizercoverage_options.Inline8bitCounters = true;
                sanitizercoverage_options.PCTable = true;
                // Due to TLS differences, stack depth tracking is only enabled on Linux
                if (get_target().os == Target::OS::Linux) {
                    sanitizercoverage_options.StackDepth = true;
                }
                mpm.addPass(SanitizerCoveragePass(sanitizercoverage_options));
            });
    }

    if (get_target().has_feature(Target::ASAN)) {
        pb.registerPipelineStartEPCallback(
            [](ModulePassManager &mpm, OptimizationLevel) {
                AddressSanitizerOptions asan_options;  // default values are good...
                asan_options.UseAfterScope = true;     // ...except this one
                constexpr bool use_global_gc = false;
                constexpr bool use_odr_indicator = true;
                constexpr auto destructor_kind = AsanDtorKind::Global;
                mpm.addPass(AddressSanitizerPass(
                    asan_options, use_global_gc, use_odr_indicator, destructor_kind));
            });
    }

    // Target::MSAN handling is sprinkled throughout the codebase,
    // there is no need to run MemorySanitizerPass here.

    if (get_target().has_feature(Target::TSAN)) {
        pb.registerOptimizerLastEPCallback(
            [](ModulePassManager &mpm, OptimizationLevel, ThinOrFullLTOPhase) {
                mpm.addPass(
                    createModuleToFunctionPassAdaptor(ThreadSanitizerPass()));
            });
    }

    for (auto &function : *module) {
        if (get_target().has_feature(Target::ASAN)) {
            function.addFnAttr(Attribute::SanitizeAddress);
        }
        if (get_target().has_feature(Target::MSAN)) {
            function.addFnAttr(Attribute::SanitizeMemory);
        }
        if (get_target().has_feature(Target::TSAN)) {
            if (should_sanitize_thread(function)) {
                function.addFnAttr(Attribute::SanitizeThread);
            }
        }
    }

    if (tm) {
        tm->registerPassBuilderCallbacks(pb);
    }

    mpm = pb.buildPerModuleDefaultPipeline(level);
    mpm.run(*module, mam);

    if (llvm::verifyModule(*module, &errs())) {
        report_fatal_error("Transformation resulted in an invalid module\n");
    }

    debug(3) << "After LLVM optimizations:\n";
    debug(2) << [&] {
        module->print(dbgs(), nullptr, false, true);
        return "";
    }();
}

void CodeGen_LLVM::sym_push(const string &name, llvm::Value *value) {
    if (!value->getType()->isVoidTy()) {
        value->setName(name);
    }
    symbol_table.push(name, value);
}

void CodeGen_LLVM::sym_pop(const string &name) {
    symbol_table.pop(name);
}

void CodeGen_LLVM::add_debug_variable(const string &name, const Type &type, llvm::Value *value, unsigned arg_no) {
    if (!debug_info || !debug_info->scope || !value || !builder->GetInsertBlock()) {
        return;
    }
    DebugInfo &d = *debug_info;
    DIType *t = (type.is_handle() && ends_with(name, ".buffer")) ? d.buffer_ptr_type : d.type_of(type);
    llvm::Type *value_type = value->getType();
    if (!t || isa<ScalableVectorType>(value_type)) {
        return;
    }
    // A bool is an i1 in a register, but a byte to the debugger.
    if (!value_type->isIntegerTy(1) &&
        module->getDataLayout().getTypeSizeInBits(value_type) != t->getSizeInBits()) {
        return;
    }
    const unsigned line = d.location->getLine();
    DILocalVariable *var =
        arg_no ?
            d.builder->createParameterVariable(d.scope, name, arg_no, d.file, line, t, /* AlwaysPreserve */ true) :
            d.builder->createAutoVariable(d.scope, name, d.file, line, t, /* AlwaysPreserve */ true);
    const DILocation *location = DILocation::get(*context, line, d.location->getColumn(), d.scope);
#if LLVM_VERSION >= 240
    d.builder->insertDbgValue(value, var, d.builder->createExpression(), location, builder->GetInsertPoint());
#else
    d.builder->insertDbgValueIntrinsic(value, var, d.builder->createExpression(), location, builder->GetInsertPoint());
#endif
}

llvm::Value *CodeGen_LLVM::sym_get(const string &name, bool must_succeed) const {
    // look in the symbol table
    if (const auto *v = symbol_table.find(name)) {
        return *v;
    }
    if (must_succeed) {
        debug(1) << "The following names are in scope:\n"
                 << symbol_table.names();
        internal_error << "Symbol not found: " << name;
    }
    return nullptr;
}

bool CodeGen_LLVM::sym_exists(const string &name) const {
    return symbol_table.contains(name);
}

Value *CodeGen_LLVM::codegen(const Expr &e) {
    internal_assert(e.defined());
    debug(4) << "Codegen: " << e.type() << ", " << e << "\n";
    value = nullptr;
    {
        DebugInfo::At debug_location(debug_info.get(), e.get(), *builder);
        e.accept(this);
    }
    internal_assert(value) << "Codegen of an expr did not produce an llvm value\n"
                           << e;

    // Halide's type system doesn't distinguish between scalars and
    // vectors of size 1, so if a codegen method returned a vector of
    // size one, just extract it out as a scalar.
    if (e.type().is_scalar() &&
        value->getType()->isVectorTy()) {
        internal_assert(get_vector_num_elements(value->getType()) == 1);
        value = builder->CreateExtractElement(value, ConstantInt::get(i32_t, 0));
    }

    // Make sure fixed/vscale property of vector types match what is expected.
    if (!value->getType()->isVoidTy()) {
        value = convert_fixed_or_scalable_vector_type(value, llvm_type_of(e.type()));
    }

    // TODO: skip this correctness check for bool vectors,
    // as eliminate_bool_vectors() will cause a discrepancy for some backends
    // (eg OpenCL, HVX, WASM); for now we're just ignoring the assert, but
    // in the long run we should improve the smarts. See https://github.com/halide/Halide/issues/4194.
    const bool is_bool_vector = e.type().is_bool() && e.type().lanes() > 1;
    bool types_match = is_bool_vector ||
                       e.type().is_handle() ||
                       value->getType()->isVoidTy() ||
                       value->getType() == llvm_type_of(e.type());
    if (!types_match) {
        debug(1) << [&] {
            std::cerr << "Unexpected LLVM type for generated expression. Expected (llvm_type_of(e.type())): ";
            llvm_type_of(e.type())->print(dbgs(), true);
            std::cerr << " got (value->getType()): ";
            value->print(dbgs(), true);
            return "\n";
        }();
    }
    internal_assert(types_match)
        << "Codegen of Expr " << e
        << " of type " << e.type()
        << " did not produce llvm IR of the corresponding llvm type.\n";
    return value;
}

void CodeGen_LLVM::codegen(const Stmt &s) {
    internal_assert(s.defined());
    debug(4) << "Codegen: " << s << "\n";
    DebugInfo::At debug_location(debug_info.get(), s.get(), *builder);
    value = nullptr;
    s.accept(this);
}

Type CodeGen_LLVM::upgrade_type_for_arithmetic(const Type &t) const {
    if (t.is_bfloat() || (t.is_float() && t.bits() < 32)) {
        return Float(32, t.lanes());
    } else if (t.is_int_or_uint() && !is_power_of_two(t.bits())) {
        return t.with_bits(next_power_of_two(t.bits()));
    } else {
        return t;
    }
}

Type CodeGen_LLVM::upgrade_type_for_argument_passing(const Type &t) const {
    if (t.is_bfloat() || (t.is_float() && t.bits() < 32)) {
        return t.with_code(halide_type_uint);
    } else {
        return t;
    }
}

Type CodeGen_LLVM::upgrade_type_for_storage(const Type &t) const {
    if (t.is_bfloat() || (t.is_float() && t.bits() < 32)) {
        return t.with_code(halide_type_uint);
    } else if (t.is_bool()) {
        return t.with_bits(8);
    } else if (t.is_handle()) {
        return UInt(64, t.lanes());
    } else if (t.is_int_or_uint() && !is_power_of_two(t.bits())) {
        return t.with_bits(next_power_of_two(t.bits()));
    } else {
        return t;
    }
}

void CodeGen_LLVM::set_effective_vscale(int vscale) {
    effective_vscale = vscale;
}

void CodeGen_LLVM::visit(const IntImm *op) {
    value = ConstantInt::getSigned(llvm_type_of(op->type), op->value);
}

void CodeGen_LLVM::visit(const UIntImm *op) {
    value = ConstantInt::get(llvm_type_of(op->type), op->value);
}

void CodeGen_LLVM::visit(const FloatImm *op) {
    if (op->type.is_bfloat()) {
        codegen(reinterpret(BFloat(16), make_const(UInt(16), bfloat16_t(op->value).to_bits())));
    } else if (op->type.bits() == 16) {
        codegen(reinterpret(Float(16), make_const(UInt(16), float16_t(op->value).to_bits())));
    } else {
        value = ConstantFP::get(llvm_type_of(op->type), op->value);
    }
}

void CodeGen_LLVM::visit(const StringImm *op) {
    value = create_string_constant(op->value);
}

void CodeGen_LLVM::visit(const Cast *op) {
    Halide::Type src = op->value.type();
    Halide::Type dst = op->type;

    if (upgrade_type_for_arithmetic(src) != src ||
        upgrade_type_for_arithmetic(dst) != dst) {
        // Handle casts to and from types for which we don't have native support.
        debug(4) << "Emulating cast from " << src << " to " << dst << "\n";
        if ((src.is_float() && src.bits() < 32) ||
            (dst.is_float() && dst.bits() < 32)) {
            string warn_msg =
                "(b)float16 type operation is emulated, which is likely to slow down the performance. "
                "If your target supports native (b)float16 operations, "
                "it could be improved by adding Target feature to enable it.\n";
            onetime_warnings.try_emplace(WarningKind::EmulatedFloat16, warn_msg);
            Expr equiv = lower_float16_cast(op);
            internal_assert(equiv.type() == op->type);
            codegen(equiv);
        } else {
            internal_error << "Cast from type: " << src
                           << " to " << dst
                           << " unimplemented\n";
        }
        return;
    }

    if (const Call *c = Call::as_intrinsic(op->value, {Call::lerp})) {
        // We want to codegen a cast of a lerp as a single thing, because it can
        // be done more intelligently than a lerp followed by a cast.
        Type t = upgrade_type_for_arithmetic(c->type);
        Type wt = upgrade_type_for_arithmetic(c->args[2].type());
        Expr e = lower_lerp(op->type,
                            cast(t, c->args[0]),
                            cast(t, c->args[1]),
                            cast(wt, c->args[2]),
                            target);
        codegen(e);
        return;
    }

    value = codegen(op->value);
    llvm::Type *llvm_dst = llvm_type_of(dst.element_of());
    if (value->getType()->isVectorTy()) {
        llvm_dst = VectorType::get(llvm_dst, dyn_cast<VectorType>(value->getType())->getElementCount());
    }

    if (dst.is_handle() && src.is_handle()) {
        value = builder->CreateBitCast(value, llvm_dst);
    } else if (dst.is_handle() || src.is_handle()) {
        internal_error << "Can't cast from " << src << " to " << dst << "\n";
    } else if (!src.is_float() && !dst.is_float()) {
        value = builder->CreateIntCast(value, llvm_dst, src.is_int());
    } else if (src.is_float() && dst.is_int()) {
        ScopedFastMath guard(this);
        value = builder->CreateFPToSI(value, llvm_dst);
    } else if (src.is_float() && dst.is_uint()) {
        // fptoui has undefined behavior on overflow. Seems reasonable
        // to get an unspecified uint on overflow, but because uint1s
        // are stored in uint8s for float->uint1 casts this undefined
        // behavior manifests itself as uint1 values greater than 1,
        // which could in turn break our bounds inference
        // guarantees. So go via uint8 in this case.
        ScopedFastMath guard(this);
        if (dst.bits() < 8) {
            value = builder->CreateFPToUI(value, llvm_type_of(dst.with_bits(8)));
            value = builder->CreateIntCast(value, llvm_dst, false);
        } else {
            value = builder->CreateFPToUI(value, llvm_dst);
        }
    } else if (src.is_int() && dst.is_float()) {
        value = builder->CreateSIToFP(value, llvm_dst);
    } else if (src.is_uint() && dst.is_float()) {
        value = builder->CreateUIToFP(value, llvm_dst);
    } else {
        internal_assert(src.is_float() && dst.is_float());
        // Float widening or narrowing
        ScopedFastMath guard(this);
        value = builder->CreateFPCast(value, llvm_dst);
    }
}

void CodeGen_LLVM::visit(const Reinterpret *op) {
    Type dst = op->type;
    llvm::Type *llvm_dst = llvm_type_of(dst);
    value = codegen(op->value);

    // Bitcast between ScalableVector and scalar is invalid in LLVM
    if (isa<ScalableVectorType>(value->getType()) && dst.is_scalar()) {
        value = scalable_to_fixed_vector_type(value);
        value = builder->CreateBitOrPointerCast(value, llvm_dst);
    } else if (isa<ScalableVectorType>(llvm_dst) && op->value.type().is_scalar()) {
        llvm::Type *llvm_dst_fixed = get_vector_type(llvm_type_of(dst.element_of()), dst.lanes(), VectorTypeConstraint::Fixed);
        value = builder->CreateBitOrPointerCast(value, llvm_dst_fixed);
        value = fixed_to_scalable_vector_type(value);
    } else if (isa<FixedVectorType>(value->getType()) && isa<ScalableVectorType>(llvm_dst)) {
        // Cannot bitcast/ptrtoint directly between fixed and scalable vectors.
        // First cast to a fixed vector of the destination element type, then convert to scalable.
        llvm::Type *llvm_dst_fixed = get_vector_type(llvm_dst->getScalarType(), dst.lanes(), VectorTypeConstraint::Fixed);
        value = builder->CreateBitOrPointerCast(value, llvm_dst_fixed);
        value = fixed_to_scalable_vector_type(value);
    } else if (isa<ScalableVectorType>(value->getType()) && isa<FixedVectorType>(llvm_dst)) {
        // Cannot bitcast/ptrtoint directly between scalable and fixed vectors.
        // First convert to a fixed vector of the source element type, then cast.
        value = scalable_to_fixed_vector_type(value);
        value = builder->CreateBitOrPointerCast(value, llvm_dst);
    } else {
        // Our `Reinterpret` expr directly maps to LLVM IR bitcast/ptrtoint/inttoptr
        // instructions with no additional handling required:
        // * bitcast between vectors and scalars is well-formed.
        // * ptrtoint/inttoptr implicitly truncates/zero-extends the integer
        //   to match the pointer size.
        value = builder->CreateBitOrPointerCast(value, llvm_dst);
    }
}

void CodeGen_LLVM::visit(const Variable *op) {
    value = sym_get(op->name);
}

template<typename Op>
bool CodeGen_LLVM::try_to_fold_vector_reduce(const Expr &a, Expr b) {
    const VectorReduce *red = a.as<VectorReduce>();
    if (!red) {
        red = b.as<VectorReduce>();
        b = a;
    }
    if (red &&
        ((std::is_same_v<Op, Add> && red->op == VectorReduce::Add) ||
         (std::is_same_v<Op, Min> && red->op == VectorReduce::Min) ||
         (std::is_same_v<Op, Max> && red->op == VectorReduce::Max) ||
         (std::is_same_v<Op, Mul> && red->op == VectorReduce::Mul) ||
         (std::is_same_v<Op, And> && red->op == VectorReduce::And) ||
         (std::is_same_v<Op, Or> && red->op == VectorReduce::Or) ||
         (std::is_same_v<Op, Call> && red->op == VectorReduce::SaturatingAdd))) {
        codegen_vector_reduce(red, b);
        return true;
    }
    return false;
}

void CodeGen_LLVM::visit(const Add *op) {
    Type t = upgrade_type_for_arithmetic(op->type);
    if (t != op->type) {
        codegen(cast(op->type, Add::make(cast(t, op->a), cast(t, op->b))));
        return;
    }

    // Some backends can fold the add into a vector reduce
    if (try_to_fold_vector_reduce<Add>(op->a, op->b)) {
        return;
    }

    Value *a = codegen(op->a);
    Value *b = codegen(op->b);
    if (op->type.is_float()) {
        ScopedFastMath guard(this);
        if (!try_vector_predication_intrinsic("llvm.vp.fadd", llvm_type_of(t), t.lanes(), AllEnabledMask(),
                                              {VPArg(a, 0), VPArg(b)})) {
            value = builder->CreateFAdd(a, b);
        }
    } else if (op->type.is_int() && op->type.bits() >= 32) {
        // We tell llvm integers don't wrap, so that it generates good
        // code for loop indices.
        // TODO(zvookin): This needs vector predication, but I can't
        // see a way to do it. May go away in introducing correct
        // index type instead of using int32_t.
        value = builder->CreateNSWAdd(a, b);
    } else {
        if (!try_vector_predication_intrinsic("llvm.vp.add", llvm_type_of(t), t.lanes(), AllEnabledMask(),
                                              {VPArg(a, 0), VPArg(b)})) {
            value = builder->CreateAdd(a, b);
        }
    }
}

void CodeGen_LLVM::visit(const Sub *op) {
    Type t = upgrade_type_for_arithmetic(op->type);
    if (t != op->type) {
        codegen(cast(op->type, Sub::make(cast(t, op->a), cast(t, op->b))));
        return;
    }

    Value *a = codegen(op->a);
    Value *b = codegen(op->b);
    if (op->type.is_float()) {
        ScopedFastMath guard(this);
        if (!try_vector_predication_intrinsic("llvm.vp.fsub", llvm_type_of(t), t.lanes(), AllEnabledMask(),
                                              {VPArg(a, 0), VPArg(b)})) {
            value = builder->CreateFSub(a, b);
        }
    } else if (op->type.is_int() && op->type.bits() >= 32) {
        // We tell llvm integers don't wrap, so that it generates good
        // code for loop indices.
        // TODO(zvookin): This needs vector predication, but I can't
        // see a way to do it. May go away in introducing correct
        // index type instead of using int32_t.
        value = builder->CreateNSWSub(a, b);
    } else {
        if (!try_vector_predication_intrinsic("llvm.vp.sub", llvm_type_of(t), t.lanes(), AllEnabledMask(),
                                              {VPArg(a, 0), VPArg(b)})) {
            value = builder->CreateSub(a, b);
        }
    }
}

void CodeGen_LLVM::visit(const Mul *op) {
    Type t = upgrade_type_for_arithmetic(op->type);
    if (t != op->type) {
        codegen(cast(op->type, Mul::make(cast(t, op->a), cast(t, op->b))));
        return;
    }

    if (try_to_fold_vector_reduce<Mul>(op->a, op->b)) {
        return;
    }

    Value *a = codegen(op->a);
    Value *b = codegen(op->b);
    if (op->type.is_float()) {
        ScopedFastMath guard(this);
        if (!try_vector_predication_intrinsic("llvm.vp.fmul", llvm_type_of(t), t.lanes(), AllEnabledMask(),
                                              {VPArg(a, 0), VPArg(b)})) {
            value = builder->CreateFMul(a, b);
        }
    } else if (op->type.is_int() && op->type.bits() >= 32) {
        // We tell llvm integers don't wrap, so that it generates good
        // code for loop indices.
        // TODO(zvookin): This needs vector predication, but I can't
        // see a way to do it. May go away in introducing correct
        // index type instead of using int32_t.
        value = builder->CreateNSWMul(a, b);
    } else {
        if (!try_vector_predication_intrinsic("llvm.vp.mul", llvm_type_of(t), t.lanes(), AllEnabledMask(),
                                              {VPArg(a, 0), VPArg(b)})) {
            value = builder->CreateMul(a, b);
        }
    }
}

void CodeGen_LLVM::visit(const Div *op) {
    user_assert(!is_const_zero(op->b)) << "Division by constant zero in expression: " << Expr(op) << "\n";

    Type t = upgrade_type_for_arithmetic(op->type);
    if (t != op->type) {
        codegen(cast(op->type, Div::make(cast(t, op->a), cast(t, op->b))));
        return;
    }

    if (op->type.is_float()) {
        // Don't call codegen() multiple times within an argument list:
        // order-of-evaluation isn't guaranteed and can vary by compiler,
        // leading to different LLVM IR ordering, which makes comparing
        // output hard.
        Value *a = codegen(op->a);
        Value *b = codegen(op->b);
        ScopedFastMath guard(this);
        if (!try_vector_predication_intrinsic("llvm.vp.fdiv", llvm_type_of(t), t.lanes(), AllEnabledMask(),
                                              {VPArg(a, 0), VPArg(b)})) {
            value = builder->CreateFDiv(a, b);
        }
    } else {
        value = codegen(lower_int_uint_div(op->a, op->b));
    }
}

void CodeGen_LLVM::visit(const Mod *op) {
    Type t = upgrade_type_for_arithmetic(op->type);
    if (t != op->type) {
        codegen(cast(op->type, Mod::make(cast(t, op->a), cast(t, op->b))));
        return;
    }

    if (op->type.is_float()) {
        value = codegen(simplify(op->a - op->b * floor(op->a / op->b)));
    } else {
        value = codegen(lower_int_uint_mod(op->a, op->b));
    }
}

void CodeGen_LLVM::visit(const Min *op) {
    Type t = upgrade_type_for_arithmetic(op->type);
    if (t != op->type) {
        codegen(cast(op->type, Min::make(cast(t, op->a), cast(t, op->b))));
        return;
    }

    if (try_to_fold_vector_reduce<Min>(op->a, op->b)) {
        return;
    }

    string a_name = unique_name('a');
    string b_name = unique_name('b');
    Expr a = Variable::make(op->a.type(), a_name);
    Expr b = Variable::make(op->b.type(), b_name);
    value = codegen(Let::make(a_name, op->a,
                              Let::make(b_name, op->b,
                                        select(a < b, a, b))));
}

void CodeGen_LLVM::visit(const Max *op) {
    Type t = upgrade_type_for_arithmetic(op->type);
    if (t != op->type) {
        codegen(cast(op->type, Max::make(cast(t, op->a), cast(t, op->b))));
        return;
    }

    if (try_to_fold_vector_reduce<Max>(op->a, op->b)) {
        return;
    }

    string a_name = unique_name('a');
    string b_name = unique_name('b');
    Expr a = Variable::make(op->a.type(), a_name);
    Expr b = Variable::make(op->b.type(), b_name);
    value = codegen(Let::make(a_name, op->a,
                              Let::make(b_name, op->b,
                                        select(a > b, a, b))));
}

void CodeGen_LLVM::visit(const EQ *op) {
    Type t = upgrade_type_for_arithmetic(op->a.type());
    if (t != op->a.type()) {
        codegen(EQ::make(cast(t, op->a), cast(t, op->b)));
        return;
    }

    Value *a = codegen(op->a);
    Value *b = codegen(op->b);
    if (t.is_float()) {
        ScopedFastMath guard(this);
        if (!try_vector_predication_comparison("llvm.vp.fcmp", op->type, AllEnabledMask(), a, b, "oeq")) {
            value = builder->CreateFCmpOEQ(a, b);
        }
    } else {
        if (!try_vector_predication_comparison("llvm.vp.icmp", op->type, AllEnabledMask(), a, b, "eq")) {
            value = builder->CreateICmpEQ(a, b);
        }
    }
}

void CodeGen_LLVM::visit(const NE *op) {
    Type t = upgrade_type_for_arithmetic(op->a.type());
    if (t != op->a.type()) {
        codegen(NE::make(cast(t, op->a), cast(t, op->b)));
        return;
    }

    Value *a = codegen(op->a);
    Value *b = codegen(op->b);
    if (t.is_float()) {
        ScopedFastMath guard(this);
        if (!try_vector_predication_comparison("llvm.vp.fcmp", op->type, AllEnabledMask(), a, b, "one")) {
            value = builder->CreateFCmpONE(a, b);
        }
    } else {
        if (!try_vector_predication_comparison("llvm.vp.icmp", op->type, AllEnabledMask(), a, b, "ne")) {
            value = builder->CreateICmpNE(a, b);
        }
    }
}

void CodeGen_LLVM::visit(const LT *op) {
    Type t = upgrade_type_for_arithmetic(op->a.type());
    if (t != op->a.type()) {
        codegen(LT::make(cast(t, op->a), cast(t, op->b)));
        return;
    }

    Value *a = codegen(op->a);
    Value *b = codegen(op->b);
    if (t.is_float()) {
        ScopedFastMath guard(this);
        if (!try_vector_predication_comparison("llvm.vp.fcmp", op->type, AllEnabledMask(), a, b, "olt")) {  // codespell:ignore olt
            value = builder->CreateFCmpOLT(a, b);
        }
    } else if (t.is_int()) {
        if (!try_vector_predication_comparison("llvm.vp.icmp", op->type, AllEnabledMask(), a, b, "slt")) {
            value = builder->CreateICmpSLT(a, b);
        }
    } else {
        if (!try_vector_predication_comparison("llvm.vp.icmp", op->type, AllEnabledMask(), a, b, "ult")) {
            value = builder->CreateICmpULT(a, b);
        }
    }
}

void CodeGen_LLVM::visit(const LE *op) {
    Type t = upgrade_type_for_arithmetic(op->a.type());
    if (t != op->a.type()) {
        codegen(LE::make(cast(t, op->a), cast(t, op->b)));
        return;
    }

    Value *a = codegen(op->a);
    Value *b = codegen(op->b);
    if (t.is_float()) {
        ScopedFastMath guard(this);
        if (!try_vector_predication_comparison("llvm.vp.fcmp", op->type, AllEnabledMask(), a, b, "ole")) {
            value = builder->CreateFCmpOLE(a, b);
        }
    } else if (t.is_int()) {
        if (!try_vector_predication_comparison("llvm.vp.icmp", op->type, AllEnabledMask(), a, b, "sle")) {
            value = builder->CreateICmpSLE(a, b);
        }
    } else {
        if (!try_vector_predication_comparison("llvm.vp.icmp", op->type, AllEnabledMask(), a, b, "ule")) {
            value = builder->CreateICmpULE(a, b);
        }
    }
}

void CodeGen_LLVM::visit(const GT *op) {
    Type t = upgrade_type_for_arithmetic(op->a.type());
    if (t != op->a.type()) {
        codegen(GT::make(cast(t, op->a), cast(t, op->b)));
        return;
    }

    Value *a = codegen(op->a);
    Value *b = codegen(op->b);

    if (t.is_float()) {
        ScopedFastMath guard(this);
        if (!try_vector_predication_comparison("llvm.vp.fcmp", op->type, AllEnabledMask(), a, b, "ogt")) {
            value = builder->CreateFCmpOGT(a, b);
        }
    } else if (t.is_int()) {
        if (!try_vector_predication_comparison("llvm.vp.icmp", op->type, AllEnabledMask(), a, b, "sgt")) {
            value = builder->CreateICmpSGT(a, b);
        }
    } else {
        if (!try_vector_predication_comparison("llvm.vp.icmp", op->type, AllEnabledMask(), a, b, "ugt")) {
            value = builder->CreateICmpUGT(a, b);
        }
    }
}

void CodeGen_LLVM::visit(const GE *op) {
    Type t = upgrade_type_for_arithmetic(op->a.type());
    if (t != op->a.type()) {
        codegen(GE::make(cast(t, op->a), cast(t, op->b)));
        return;
    }

    Value *a = codegen(op->a);
    Value *b = codegen(op->b);
    if (t.is_float()) {
        ScopedFastMath guard(this);
        if (!try_vector_predication_comparison("llvm.vp.fcmp", op->type, AllEnabledMask(), a, b, "oge")) {
            value = builder->CreateFCmpOGE(a, b);
        }
    } else if (t.is_int()) {
        if (!try_vector_predication_comparison("llvm.vp.icmp", op->type, AllEnabledMask(), a, b, "sge")) {
            value = builder->CreateICmpSGE(a, b);
        }
    } else {
        if (!try_vector_predication_comparison("llvm.vp.icmp", op->type, AllEnabledMask(), a, b, "uge")) {
            value = builder->CreateICmpUGE(a, b);
        }
    }
}

void CodeGen_LLVM::visit(const And *op) {
    if (try_to_fold_vector_reduce<And>(op->a, op->b)) {
        return;
    }

    Value *a = codegen(op->a);
    Value *b = codegen(op->b);
    if (!try_vector_predication_intrinsic("llvm.vp.and", llvm_type_of(op->type), op->type.lanes(),
                                          AllEnabledMask(), {VPArg(a, 0), VPArg(b)})) {
        value = builder->CreateAnd(a, b);
    }
}

void CodeGen_LLVM::visit(const Or *op) {
    if (try_to_fold_vector_reduce<Or>(op->a, op->b)) {
        return;
    }

    Value *a = codegen(op->a);
    Value *b = codegen(op->b);
    if (!try_vector_predication_intrinsic("llvm.vp.or", llvm_type_of(op->type), op->type.lanes(),
                                          AllEnabledMask(), {VPArg(a, 0), VPArg(b)})) {
        value = builder->CreateOr(a, b);
    }
}

void CodeGen_LLVM::visit(const Not *op) {
    Value *a = codegen(op->a);
    if (!try_vector_predication_intrinsic("llvm.vp.not", llvm_type_of(op->type), op->type.lanes(),
                                          AllEnabledMask(), {VPArg(a, 0)})) {
        value = builder->CreateNot(a);
    }
}

void CodeGen_LLVM::visit(const Select *op) {
    Expr cond = op->condition;
    if (const Broadcast *bc = cond.as<Broadcast>()) {
        cond = bc->value;
    }
    Value *cmp = codegen(cond);
    Value *a = codegen(op->true_value);
    Value *b = codegen(op->false_value);
    if (a->getType()->isVectorTy()) {
        cmp = match_vector_type_scalable(cmp, a);
        b = match_vector_type_scalable(b, a);
    }

    if (!try_vector_predication_intrinsic("llvm.vp.select", llvm_type_of(op->type), op->type.lanes(),
                                          NoMask(), {VPArg(cmp), VPArg(a, 0), VPArg(b)})) {
        value = builder->CreateSelect(cmp, a, b);
    }
}

namespace {
Expr promote_64(const Expr &e) {
    if (const Add *a = e.as<Add>()) {
        return Add::make(promote_64(a->a), promote_64(a->b));
    } else if (const Sub *s = e.as<Sub>()) {
        return Sub::make(promote_64(s->a), promote_64(s->b));
    } else if (const Mul *m = e.as<Mul>()) {
        return Mul::make(promote_64(m->a), promote_64(m->b));
    } else if (const Min *m = e.as<Min>()) {
        return Min::make(promote_64(m->a), promote_64(m->b));
    } else if (const Max *m = e.as<Max>()) {
        return Max::make(promote_64(m->a), promote_64(m->b));
    } else {
        return cast(Int(64), e);
    }
}
}  // namespace

Value *CodeGen_LLVM::codegen_buffer_pointer(const string &buffer, Halide::Type type, Expr index) {
    // Find the base address from the symbol table
    Value *base_address = symbol_table.get(buffer);
    return codegen_buffer_pointer(base_address, type, std::move(index));
}

Value *CodeGen_LLVM::codegen_buffer_pointer(Value *base_address, Halide::Type type, Expr index) {
    // Promote index to 64-bit on targets that use 64-bit pointers.
    const llvm::DataLayout &d = module->getDataLayout();
    if (promote_indices() && d.getPointerSize() == 8) {
        index = promote_64(index);
    }
    return codegen_buffer_pointer(base_address, type, codegen(index));
}

Value *CodeGen_LLVM::codegen_buffer_pointer(const string &buffer, Halide::Type type, Value *index) {
    // Find the base address from the symbol table
    Value *base_address = symbol_table.get(buffer);
    return codegen_buffer_pointer(base_address, type, index);
}

Value *CodeGen_LLVM::codegen_buffer_pointer(Value *base_address, Halide::Type type, Value *index) {
    type = upgrade_type_for_storage(type);
    llvm::Type *load_type = llvm_type_of(type);

    llvm::Constant *constant_index = dyn_cast<llvm::Constant>(index);
    if (constant_index && constant_index->isNullValue() && !index->getType()->isVectorTy()) {
        return base_address;
    }

    // Promote index to 64-bit on targets that use 64-bit pointers.
    const llvm::DataLayout &d = module->getDataLayout();
    if (d.getPointerSize() == 8) {
        llvm::Type *index_type = index->getType();
        llvm::Type *desired_index_type = i64_t;
        if (isa<VectorType>(index_type)) {
            desired_index_type = VectorType::get(desired_index_type,
                                                 dyn_cast<VectorType>(index_type)->getElementCount());
        }
        index = builder->CreateIntCast(index, desired_index_type, true);
    }

    return CreateInBoundsGEP(builder.get(), load_type, base_address, index);
}

void CodeGen_LLVM::add_tbaa_metadata(llvm::Instruction *inst, string buffer, const Expr &index) {

    // Get the unique name for the block of memory this allocate node
    // is using.
    buffer = get_allocation_name(buffer);

    // If the index is constant, we generate some TBAA info that helps
    // LLVM understand our loads/stores aren't aliased.
    bool constant_index = false;
    int64_t base = 0;
    int64_t width = 1;

    if (index.defined()) {
        if (const Ramp *ramp = index.as<Ramp>()) {
            auto pstride = as_const_int(ramp->stride);
            auto pbase = as_const_int(ramp->base);
            if (pstride && pbase) {
                // We want to find the smallest aligned width and offset
                // that contains this ramp.
                int64_t stride = *pstride;
                int64_t lo = *pbase;
                int64_t hi = lo + (ramp->lanes - 1) * stride;
                if (stride < 0) {
                    std::swap(lo, hi);
                }
                // Indices below zero can only come from lanes masked off by
                // a predicate. The blocks below are aligned relative to the
                // start of the buffer, so they can't describe a range that
                // straddles it. Fall back to just the buffer-level node.
                if (lo >= 0) {
                    base = lo;
                    width = next_power_of_two(hi - lo + 1);

                    while (base % width) {
                        base -= base % width;
                        width *= 2;
                    }
                    constant_index = true;
                }
            }
        } else {
            auto pbase = as_const_int(index);
            if (pbase && *pbase >= 0) {
                base = *pbase;
                constant_index = true;
            }
        }
    }

    llvm::MDBuilder builder(*context);

    // Add type-based-alias-analysis metadata to the pointer, so that
    // loads and stores to different buffers can get reordered.
    MDNode *tbaa = builder.createTBAARoot("Halide buffer");

    tbaa = builder.createTBAAScalarTypeNode(buffer, tbaa);

    // We also add metadata for constant indices to allow loads and
    // stores to the same buffer to get reordered.
    if (constant_index) {
        for (int w = 1024; w >= width; w /= 2) {
            int64_t b = (base / w) * w;

            std::stringstream level;
            level << buffer << ".width" << w << ".base" << b;
            tbaa = builder.createTBAAScalarTypeNode(level.str(), tbaa);
        }
    }

    tbaa = builder.createTBAAStructTagNode(tbaa, tbaa, 0);

    inst->setMetadata("tbaa", tbaa);
}

void CodeGen_LLVM::function_does_not_access_memory(llvm::Function *fn) {
    fn->addFnAttr("memory(none)");
}

void CodeGen_LLVM::emit_streaming_store_fence() {
}

void CodeGen_LLVM::add_streaming_metadata(llvm::Instruction *inst) {
    llvm::MDNode *nontemporal_node = llvm::MDNode::get(
        *context, llvm::ConstantAsMetadata::get(ConstantInt::get(i32_t, 1)));
    inst->setMetadata(llvm::LLVMContext::MD_nontemporal, nontemporal_node);
}

void CodeGen_LLVM::add_streaming_load_metadata(llvm::Instruction *inst) {
    // There are no non-temporal loads narrower than 32 bits, and X86 isel
    // crashes on them ("Unsupported store size"). Scalar loads hit this when
    // inserted into vectors, as do masked loads, which LLVM 24+ scalarizes
    // with the metadata intact.
    llvm::Type *t = inst->getType();
    const bool masked = isa<llvm::IntrinsicInst>(inst);
    const uint64_t bits = masked ? t->getScalarSizeInBits() : t->getPrimitiveSizeInBits().getKnownMinValue();
    if (bits < 32) {
        return;
    }
    add_streaming_metadata(inst);
}

void CodeGen_LLVM::visit(const Load *op) {
    // Convert from the storage representation of the type.
    Type storage_type = upgrade_type_for_storage(op->type);
    if (op->type != storage_type) {
        Expr load = Load::make(storage_type, op->name, op->index, op->image,
                               op->param, op->predicate, op->alignment, op->is_streaming);
        codegen(op->type.is_bool() ? cast(op->type, load) : reinterpret(op->type, load));
        return;
    }

    // Predicated load
    if (!is_const_one(op->predicate)) {
        codegen_predicated_load(op);
        return;
    }

    // Inside a compare-and-swap loop, any load from the buffer being updated
    // must reuse the compared value rather than reloading from memory.
    //
    // A single-address CAS loop cannot atomically synchronize a load from one
    // site with a store to a different site (two racing threads updating each
    // other's targets could both load before either stores). Halide's
    // scheduling model and earlier lowering passes only produce lock-free
    // atomic updates when self-loads read the same site being stored. However,
    // we cannot statically assert op->index == active_cas.index because
    // lowering (for example, ClampUnsafeAccesses or conditional self-loads
    // like select(idx == 0, f(0), f(idx))) can leave syntactically distinct
    // index Exprs that agree whenever the loaded value is actually used.
    // Assert that the indices are not provably distinct as a sanity check,
    // then use active_cas.cmp directly.
    if (active_cas.cmp && op->name == active_cas.buffer) {
        internal_assert(op->type.is_scalar());
        internal_assert(active_cas.cmp->getType() == llvm_type_of(op->type));
        internal_assert(op->index.type() == active_cas.index.type());
        internal_assert(!is_const_zero(simplify(op->index == active_cas.index)));
        value = active_cas.cmp;
        return;
    }

    // There are several cases. Different architectures may wish to override some.
    if (op->type.is_scalar()) {
        // Scalar loads
        Value *ptr = codegen_buffer_pointer(op->name, op->type, op->index);
        LoadInst *load = builder->CreateAlignedLoad(llvm_type_of(op->type), ptr, llvm::Align(op->type.bytes()));
        add_tbaa_metadata(load, op->name, op->index);
        if (op->is_streaming) {
            add_streaming_load_metadata(load);
        }
        value = load;
    } else {
        const Ramp *ramp = op->index.as<Ramp>();
        const IntImm *stride = ramp ? ramp->stride.as<IntImm>() : nullptr;

        llvm::Type *load_type = llvm_type_of(op->type.element_of());
        if (ramp && stride && stride->value == 1) {
            value = codegen_dense_vector_load(op);
        } else if (ramp && stride && stride->value == -1) {
            // Load the vector and then flip it in-place
            Expr flipped_base = ramp->base - ramp->lanes + 1;
            Expr flipped_stride = make_one(flipped_base.type());
            Expr flipped_index = Ramp::make(flipped_base, flipped_stride, ramp->lanes);
            ModulusRemainder align = op->alignment;
            // Switch to the alignment of the last lane
            align = align - (ramp->lanes - 1);
            Expr flipped_load = op->with(flipped_index, op->predicate, align);

            Value *flipped = codegen(flipped_load);

            value = reverse_vector(flipped);
        } else if (ramp) {
            // Gather without generating the indices as a vector
            Value *ptr = codegen_buffer_pointer(op->name, op->type.element_of(), ramp->base);
            Value *stride = codegen(ramp->stride);
            value = PoisonValue::get(llvm_type_of(op->type));
            for (int i = 0; i < ramp->lanes; i++) {
                Value *lane = ConstantInt::get(i32_t, i);
                LoadInst *val = builder->CreateLoad(load_type, ptr);
                add_tbaa_metadata(val, op->name, op->index);
                if (op->is_streaming) {
                    add_streaming_load_metadata(val);
                }
                value = builder->CreateInsertElement(value, val, lane);
                ptr = CreateInBoundsGEP(builder.get(), load_type, ptr, stride);
            }
        } else if ((false)) { /* should_scalarize(op->index) */
            // TODO: put something sensible in for
            // should_scalarize. Probably a good idea if there are no
            // loads in it, and it's all int32.

            // Compute the index as scalars, and then do a gather
            Value *vec = PoisonValue::get(llvm_type_of(op->type));
            for (int i = 0; i < op->type.lanes(); i++) {
                Expr idx = extract_lane(op->index, i);
                Value *ptr = codegen_buffer_pointer(op->name, op->type.element_of(), idx);
                LoadInst *val = builder->CreateLoad(load_type, ptr);
                add_tbaa_metadata(val, op->name, op->index);
                if (op->is_streaming) {
                    add_streaming_load_metadata(val);
                }
                vec = builder->CreateInsertElement(vec, val, ConstantInt::get(i32_t, i));
            }
            value = vec;
        } else {
            // General gathers
            Value *index = codegen(op->index);
            Value *vec = PoisonValue::get(llvm_type_of(op->type));
            for (int i = 0; i < op->type.lanes(); i++) {
                Value *idx = builder->CreateExtractElement(index, ConstantInt::get(i32_t, i));
                Value *ptr = codegen_buffer_pointer(op->name, op->type.element_of(), idx);
                LoadInst *val = builder->CreateLoad(load_type, ptr);
                add_tbaa_metadata(val, op->name, op->index);
                if (op->is_streaming) {
                    add_streaming_load_metadata(val);
                }
                vec = builder->CreateInsertElement(vec, val, ConstantInt::get(i32_t, i));
            }
            value = vec;
        }
    }
}

void CodeGen_LLVM::visit(const Ramp *op) {
    internal_assert(op->base.type().is_scalar()) << "Nested vector reached codegen: " << Expr(op) << "\n";
    if (is_const(op->stride) && !is_const(op->base)) {
        // If the stride is const and the base is not (e.g. ramp(x, 1,
        // 4)), we can lift out the stride and broadcast the base so
        // we can do a single vector broadcast and add instead of
        // repeated insertion
        Expr broadcast = Broadcast::make(op->base, op->lanes);
        Expr ramp = Ramp::make(make_zero(op->base.type()), op->stride, op->lanes);
        value = codegen(broadcast + ramp);
    } else if (!is_const(op->stride)) {
        Expr broadcast_base = Broadcast::make(op->base, op->lanes);
        Expr broadcast_stride = Broadcast::make(op->stride, op->lanes);
        Expr ramp = Ramp::make(make_zero(op->base.type()), make_one(op->base.type()), op->lanes);
        value = codegen(broadcast_base + broadcast_stride * ramp);
    } else {
        internal_assert(is_const(op->base) && is_const(op->stride));
        // At this point base and stride should be constant. Generate
        // an insert element sequence. The code will be lifted to a
        // constant vector stored in .rodata or similar.
        Value *base = codegen(op->base);
        Value *stride = codegen(op->stride);

        value = PoisonValue::get(llvm_type_of(op->type));
        for (int i = 0; i < op->type.lanes(); i++) {
            if (i > 0) {
                if (op->type.is_float()) {
                    ScopedFastMath guard(this);
                    base = builder->CreateFAdd(base, stride);
                } else if (op->type.is_int() && op->type.bits() >= 32) {
                    base = builder->CreateNSWAdd(base, stride);
                } else {
                    base = builder->CreateAdd(base, stride);
                }
            }
            value = builder->CreateInsertElement(value, base, ConstantInt::get(i32_t, i));
        }
    }
}

llvm::Value *CodeGen_LLVM::create_broadcast(llvm::Value *v, int lanes) {
    Constant *poison = PoisonValue::get(get_vector_type(v->getType(), lanes));
    Constant *zero = ConstantInt::get(i32_t, 0);
    v = builder->CreateInsertElement(poison, v, zero);
    Constant *zeros = get_splat(lanes, zero);
    return builder->CreateShuffleVector(v, poison, zeros);
}

void CodeGen_LLVM::visit(const Broadcast *op) {
    internal_assert(op->value.type().is_scalar()) << "Nested vector reached codegen: " << Expr(op) << "\n";
    Value *v = codegen(op->value);
    value = create_broadcast(v, op->lanes);
}

Value *CodeGen_LLVM::interleave_vectors(const std::vector<Value *> &vecs) {
    internal_assert(!vecs.empty());
    for (size_t i = 1; i < vecs.size(); i++) {
        internal_assert(vecs[0]->getType() == vecs[i]->getType());
    }
    int vec_elements = get_vector_num_elements(vecs[0]->getType());
    const int num_vecs = (int)vecs.size();

    int factor = gcd(vec_elements, num_vecs);

    if (num_vecs == 1) {
        return vecs[0];
    } else if (num_vecs == 2) {
        Value *a = vecs[0];
        Value *b = vecs[1];
        vector<int> indices(vec_elements * 2);
        for (int i = 0; i < vec_elements * 2; i++) {
            indices[i] = i % 2 == 0 ? i / 2 : i / 2 + vec_elements;
        }
        return shuffle_vectors(a, b, indices);
    } else if (factor == 1) {
        // The number of vectors and the vector length is
        // coprime. (E.g. interleaving an odd number of vectors of some
        // power-of-two length). Use the algorithm from "A Decomposition for
        // In-place Matrix Transposition" by Catanzaro et al.
        std::vector<Value *> v = vecs;

        // Using unary shuffles, get each element into the right ultimate
        // lane. This works out without collisions because the number of vectors
        // and the length of each vector is coprime.
        std::vector<int> shuffle(vec_elements);
        for (int i = 0; i < num_vecs; i++) {
            for (int j = 0; j < vec_elements; j++) {
                int k = j * num_vecs + i;
                shuffle[k % vec_elements] = j;
            }
            v[i] = shuffle_vectors(v[i], v[i], shuffle);
        }

        // We intentionally don't put an optimization fence after the unary
        // shuffles, because some architectures have a two-way shuffle, so it
        // helps to fuse the unary shuffle into the first layer of two-way
        // blends below.

        // Now we need to transfer the elements across the vectors. If we
        // reorder the vectors, this becomes a rotation across the vectors of a
        // different amount per lane.
        std::vector<Value *> new_v(v.size());
        for (int i = 0; i < num_vecs; i++) {
            int j = (i * vec_elements) % num_vecs;
            new_v[i] = v[j];
        }
        v.swap(new_v);

        std::vector<int> rotation(vec_elements, 0);
        for (int i = 0; i < vec_elements; i++) {
            int k = (i * num_vecs) % vec_elements;
            rotation[k] = (i * num_vecs) / vec_elements;
        }
        internal_assert(rotation[0] == 0);

        // We'll handle each bit of the rotation one at a time with a two-way
        // shuffle.
        int d = 1;
        while (d < num_vecs) {

            for (int i = 0; i < vec_elements; i++) {
                shuffle[i] = ((rotation[i] & d) == 0) ? i : (i + vec_elements);
            }

            for (int i = 0; i < num_vecs; i++) {
                int j = (i + num_vecs - d) % num_vecs;
                new_v[i] = shuffle_vectors(v[i], v[j], shuffle);
            }

            v.swap(new_v);

            d *= 2;
        }

        return concat_vectors(v);
    } else {
        // The number of vectors shares a factor with the length of the
        // vectors. Pick some factor of the number of vectors, interleave in
        // separate groups, and then interleave the results. Do the largest
        // power of two factor first.
        int f = largest_power_of_two_factor(num_vecs);
        if (f == 1 || f == num_vecs) {
            for (int i = 2; i < num_vecs; i++) {
                if (num_vecs % i == 0) {
                    f = i;
                    break;
                }
            }
        }

        // if f == 1 then the vector length is a multiple of the
        // interleaving factor and the number of vectors is prime but not two
        // (e.g. vec_elements = 24 and num_vecs = 3). Pad each vector out to a
        // power of two size, interleave, and discard the tail of the
        // result. This buys us some extra room to run Catanzaro's algorithm in.
        if (f == 1) {
            int padded_size = next_power_of_two(vec_elements);
            std::vector<Value *> padded(num_vecs);
            for (int i = 0; i < num_vecs; i++) {
                // slice_vector can also be used to pad with don't cares
                padded[i] = slice_vector(vecs[i], 0, padded_size);
            }
            Value *v = interleave_vectors(padded);
            return slice_vector(v, 0, num_vecs * vec_elements);
        }

        internal_assert(f > 1 && f < num_vecs && num_vecs % f == 0)
            << f << " " << num_vecs << " " << factor;

        vector<vector<Value *>> groups(f);
        for (int i = 0; i < num_vecs; i++) {
            groups[i % f].push_back(vecs[i]);
        }

        // Interleave each group
        vector<Value *> interleaved(f);
        for (int i = 0; i < f; i++) {
            interleaved[i] = optimization_fence(interleave_vectors(groups[i]));
        }

        // Interleave the result
        return interleave_vectors(interleaved);
    }
}

std::vector<Value *> CodeGen_LLVM::deinterleave_vector(Value *vec, int num_vecs) {
    int vec_elements = get_vector_num_elements(vec->getType());
    internal_assert(vec_elements % num_vecs == 0);
    vec_elements /= num_vecs;

    int factor = gcd(vec_elements, num_vecs);

    if (num_vecs == 1) {
        return {vec};
    } else if (num_vecs == 2) {
        std::vector<Value *> result(2);
        std::vector<int> indices(vec_elements);
        for (int i = 0; i < vec_elements; i++) {
            indices[i] = i * 2;
        }
        result[0] = shuffle_vectors(vec, vec, indices);
        for (int i = 0; i < vec_elements; i++) {
            indices[i]++;
        }
        result[1] = shuffle_vectors(vec, vec, indices);
        return result;
    } else if (factor == 1) {
        // Use the inverse of Catanzaro's algorithm from above. We slice into
        // distinct vectors, then rotate each element into the correct final
        // vector, then do a unary permutation of each vector.

        // Instead of concatenating, we slice.
        std::vector<Value *> v(num_vecs);
        for (int i = 0; i < num_vecs; i++) {
            v[i] = slice_vector(vec, i * vec_elements, vec_elements);
        }

        // Compute the same rotation as above
        std::vector<int> rotation(vec_elements, 0);
        for (int i = 0; i < vec_elements; i++) {
            int k = (i * num_vecs) % vec_elements;
            rotation[k] = (i * num_vecs) / vec_elements;
        }
        internal_assert(rotation[0] == 0);

        // We'll handle each bit of the rotation one at a time with a two-way
        // shuffle.
        std::vector<int> shuffle(vec_elements);
        std::vector<Value *> new_v(v.size());
        int d = 1;
        while (d < num_vecs) {

            for (int i = 0; i < vec_elements; i++) {
                shuffle[i] = ((rotation[i] & d) == 0) ? i : (i + vec_elements);
            }

            for (int i = 0; i < num_vecs; i++) {
                // The rotation is in the opposite direction to the interleaving
                // version, so num_vecs - d becomes just d.
                int j = (i + d) % num_vecs;
                // An optimization fence here keeps it as a blend and stops it
                // from getting fused with the unary shuffle below.
                new_v[i] = optimization_fence(shuffle_vectors(v[i], v[j], shuffle));
            }

            v.swap(new_v);
            d *= 2;
        }

        // Now reorder the vectors in the inverse order to the above.
        for (int i = 0; i < num_vecs; i++) {
            int j = (i * vec_elements) % num_vecs;
            // j and i are swapped below, because we're doing the inverse of the
            // algorithm above. This map is 1:1 because vec_elements and
            // num_vecs are coprime, so every slot of new_v is stored to.
            new_v[j] = v[i];
        }
        v.swap(new_v);

        // The elements are now in the correct vector. Finish up with a unary
        // shuffle of each.
        for (int i = 0; i < num_vecs; i++) {
            for (int j = 0; j < vec_elements; j++) {
                int k = j * num_vecs + i;
                // This is the inverse shuffle of the interleaving version, so
                // the index and the arg of the assignment below are swapped
                // compared to the above.
                shuffle[j] = k % vec_elements;
            }

            v[i] = shuffle_vectors(v[i], v[i], shuffle);
        }

        return v;

    } else {
        // Do a lower-factor deinterleave, then deinterleave each result
        // again. We know there's a non-trivial factor because if it were prime
        // the gcd above would have been 1. Do the largest power-of-two factor
        // first.
        int f = largest_power_of_two_factor(num_vecs);
        if (f == 1 || f == num_vecs) {
            for (int i = 2; i < num_vecs; i++) {
                if (num_vecs % i == 0) {
                    f = i;
                    break;
                }
            }
        }

        // if f == 1 then the final vector length is a multiple of the
        // deinterleaving factor and the number of vectors is prime but not two
        // (e.g. vec_elements = 24 and num_vecs = 3). Pad the vector out to a
        // power of two size, deinterleave, and discard the tail of each vector
        // result. This buys us some extra room to run Catanzaro's algorithm in.
        if (f == 1) {
            int padded_size = next_power_of_two(vec_elements);
            Value *padded = slice_vector(vec, 0, padded_size * num_vecs);
            std::vector<Value *> result = deinterleave_vector(padded, num_vecs);
            for (int i = 0; i < num_vecs; i++) {
                result[i] = slice_vector(result[i], 0, vec_elements);
            }
            return result;
        }

        internal_assert(f > 1 && f < num_vecs && num_vecs % f == 0)
            << f << " " << num_vecs << " " << factor;

        auto partial = deinterleave_vector(vec, f);
        std::vector<Value *> result(num_vecs);
        for (size_t i = 0; i < partial.size(); i++) {
            Value *v = partial[i];
            auto vecs = deinterleave_vector(v, num_vecs / f);
            for (size_t j = 0; j < vecs.size(); j++) {
                result[j * f + i] = vecs[j];
            }
        }

        return result;
    }
}

void CodeGen_LLVM::scalarize(const Expr &e) {
    llvm::Type *result_type = llvm_type_of(e.type());

    Value *result = PoisonValue::get(result_type);

    for (int i = 0; i < e.type().lanes(); i++) {
        Value *v = codegen(extract_lane(e, i));
        result = builder->CreateInsertElement(result, v, ConstantInt::get(i32_t, i));
    }
    value = result;
}

void CodeGen_LLVM::codegen_predicated_store(const Store *op) {
    const Ramp *ramp = op->index.as<Ramp>();
    if (ramp && is_const_one(ramp->stride) && !emit_atomic_stores) {  // Dense vector store
        debug(4) << "Predicated dense vector store\n\t" << Stmt(op) << "\n";
        Value *vpred = codegen(op->predicate);
        Halide::Type value_type = op->value.type();
        Value *val = codegen(op->value);
        vpred = match_vector_type_scalable(vpred, value);
        int alignment = value_type.bytes();
        int native_bytes = native_vector_bits() / 8;

        // Boost the alignment if possible, up to the native vector width.
        ModulusRemainder mod_rem = op->alignment;
        while ((mod_rem.remainder & 1) == 0 &&
               (mod_rem.modulus & 1) == 0 &&
               alignment < native_bytes) {
            mod_rem.modulus /= 2;
            mod_rem.remainder /= 2;
            alignment *= 2;
        }

        // If it is an external buffer, then we cannot assume that its pointer
        // is aligned to at least the native vector width. However, we may be able to do
        // better than just assuming that it is unaligned.
        if (op->param.defined()) {
            alignment = gcd(alignment, external_buffer_alignment(op->param));
        }

        // For dense vector stores wider than the native vector
        // width, bust them up into native vectors.
        int store_lanes = value_type.lanes();
        int native_lanes = maximum_vector_bits() / value_type.bits();
        if (op->is_streaming) {
            native_lanes = std::max(native_lanes, minimum_streaming_vector_bits / value_type.bits());
        }

        for (int i = 0; i < store_lanes; i += native_lanes) {
            int slice_lanes = std::min(native_lanes, store_lanes - i);
            Expr slice_base = simplify(ramp->base + i);
            Expr slice_stride = make_one(slice_base.type());
            Expr slice_index = slice_lanes == 1 ? slice_base : Ramp::make(slice_base, slice_stride, slice_lanes);
            Value *slice_val = slice_vector(val, i, slice_lanes);
            Value *vec_ptr = codegen_buffer_pointer(op->name, value_type.element_of(), slice_base);

            Value *slice_mask = slice_vector(vpred, i, slice_lanes);
            Instruction *store;
            if (try_vector_predication_intrinsic("llvm.vp.store", void_t, slice_lanes, slice_mask,
                                                 {VPArg(slice_val, 0), VPArg(vec_ptr, 1, alignment)})) {
                store = dyn_cast<Instruction>(value);
            } else {
#if LLVM_VERSION >= 230 && LLVM_VERSION < 240
                // LLVM 23 cannot scalarize a one-lane masked-store mask with SVE enabled.
                // Fixed upstream in https://github.com/llvm/llvm-project/pull/230202.
                if (target.arch == Target::ARM && target.bits == 64 &&
                    target.has_feature(Target::SVE2) && slice_lanes == 1) {
                    if (slice_val->getType()->isVectorTy()) {
                        slice_val = builder->CreateExtractElement(slice_val, (uint64_t)0);
                    }
                    if (slice_mask->getType()->isVectorTy()) {
                        slice_mask = builder->CreateExtractElement(slice_mask, (uint64_t)0);
                    }
                    BasicBlock *store_bb = BasicBlock::Create(*context, "predicated_store", function);
                    BasicBlock *after_bb = BasicBlock::Create(*context, "after_predicated_store", function);
                    builder->CreateCondBr(slice_mask, store_bb, after_bb);
                    builder->SetInsertPoint(store_bb);
                    store = builder->CreateAlignedStore(slice_val, vec_ptr, llvm::Align(alignment));
                    builder->CreateBr(after_bb);
                    builder->SetInsertPoint(after_bb);
                } else
#endif
                {
                    if (!slice_val->getType()->isVectorTy()) {
                        slice_val = create_broadcast(slice_val, 1);
                    }
                    if (!slice_mask->getType()->isVectorTy()) {
                        slice_mask = create_broadcast(slice_mask, 1);
                    }
                    store = builder->CreateMaskedStore(slice_val, vec_ptr, llvm::Align(alignment), slice_mask);
                }
            }
            add_tbaa_metadata(store, op->name, slice_index);
            if (op->is_streaming) {
                add_streaming_metadata(store);
            }
        }
    } else {  // It's not dense vector store, we need to scalarize it
        debug(4) << "Scalarize predicated vector store\n";
        Type value_type = op->value.type().element_of();
        Value *vpred = codegen(op->predicate);
        Value *vval = codegen(op->value);
        Value *vindex = codegen(op->index);
        for (int i = 0; i < op->index.type().lanes(); i++) {
            Constant *lane = ConstantInt::get(i32_t, i);
            Value *p = vpred;
            Value *v = vval;
            Value *idx = vindex;
            if (op->index.type().lanes() > 1) {
                p = builder->CreateExtractElement(p, lane);
                v = builder->CreateExtractElement(v, lane);
                idx = builder->CreateExtractElement(idx, lane);
            }
            internal_assert(p && v && idx);

            if (p->getType() != i1_t) {
                p = builder->CreateIsNotNull(p);
            }

            BasicBlock *true_bb = BasicBlock::Create(*context, "true_bb", function);
            BasicBlock *after_bb = BasicBlock::Create(*context, "after_bb", function);
            builder->CreateCondBr(p, true_bb, after_bb);

            builder->SetInsertPoint(true_bb);

            // Scalar
            Value *ptr = codegen_buffer_pointer(op->name, value_type, idx);
            StoreInst *store = builder->CreateAlignedStore(v, ptr, llvm::Align(value_type.bytes()));
            if (emit_atomic_stores) {
                store->setAtomic(AtomicOrdering::Monotonic);
            } else if (op->is_streaming) {
                add_streaming_metadata(store);
            }

            builder->CreateBr(after_bb);
            builder->SetInsertPoint(after_bb);
        }
    }
}

int CodeGen_LLVM::external_buffer_alignment(const Parameter &p) const {
    return p.host_alignment();
}

llvm::Value *CodeGen_LLVM::codegen_vector_load(const Type &type, const std::string &name, const Expr &base,
                                               const Buffer<> &image, const Parameter &param, const ModulusRemainder &alignment,
                                               bool is_streaming, llvm::Value *vpred, bool slice_to_native, llvm::Value *stride) {
    debug(4) << "Vectorize predicated dense vector load:\n\t"
             << "(" << type << ")" << name << "[ramp(base, 1, " << type.lanes() << ")]\n";
    int align_bytes = type.bytes();  // The size of a single element

    int native_bits = native_vector_bits();
    int native_bytes = native_bits / 8;

    // We assume halide_malloc for the platform returns buffers
    // aligned to at least the native vector width. So this is the
    // maximum alignment we can infer based on the index alone.

    // Boost the alignment if possible, up to the native vector width.
    ModulusRemainder mod_rem = alignment;
    while ((mod_rem.remainder & 1) == 0 &&
           (mod_rem.modulus & 1) == 0 &&
           align_bytes < native_bytes) {
        mod_rem.modulus /= 2;
        mod_rem.remainder /= 2;
        align_bytes *= 2;
    }

    // If it is an external buffer, then we cannot assume that its pointer
    // is aligned to at least native vector width. However, we may be able to do
    // better than just assuming that it is unaligned.
    if (param.defined()) {
        align_bytes = gcd(align_bytes, external_buffer_alignment(param));
    } else if (get_target().has_feature(Target::JIT) && image.defined()) {
        // If we're JITting, use the actual pointer value to determine alignment for embedded buffers.
        align_bytes = gcd(align_bytes, (int)(((uintptr_t)image.data()) & std::numeric_limits<int>::max()));
    }

    // For dense vector loads wider than the native vector
    // width, bust them up into native vectors
    int load_lanes = type.lanes();
    int native_lanes = slice_to_native ? std::max(1, maximum_vector_bits() / type.bits()) : load_lanes;
    if (slice_to_native && is_streaming) {
        native_lanes = std::max(native_lanes, minimum_streaming_vector_bits / type.bits());
    }
    vector<Value *> slices;
    for (int i = 0; i < load_lanes; i += native_lanes) {
        int slice_lanes = std::min(native_lanes, load_lanes - i);
        Expr slice_base = simplify(base + i);
        Expr slice_stride = make_one(slice_base.type());
        Expr slice_index = slice_lanes == 1 ? slice_base : Ramp::make(slice_base, slice_stride, slice_lanes);
        llvm::Type *slice_type = get_vector_type(llvm_type_of(type.element_of()), slice_lanes);
        Value *vec_ptr = codegen_buffer_pointer(name, type.element_of(), slice_base);

        Value *slice_mask = (vpred != nullptr) ? match_vector_type_scalable(slice_vector(vpred, i, slice_lanes), slice_type) : nullptr;
        MaskVariant vp_slice_mask = slice_mask ? MaskVariant(slice_mask) : AllEnabledMask();

        Instruction *load_inst = nullptr;
        // In this path, strided predicated loads are only handled if vector
        // predication is enabled. Otherwise this would be scalarized at a higher
        // level. Assume that if stride is passed, this is not dense, though
        // LLVM should codegen the same thing for a constant 1 strided load as
        // for a non-strided load.
        if (stride) {
            if (get_target().bits == 64 && !stride->getType()->isIntegerTy(64)) {
                stride = builder->CreateIntCast(stride, i64_t, true);
            }
            if (try_vector_predication_intrinsic("llvm.experimental.vp.strided.load", VPResultType(slice_type, 0),
                                                 slice_lanes, vp_slice_mask,
                                                 {VPArg(vec_ptr, 1, align_bytes), VPArg(stride, 2)})) {
                load_inst = dyn_cast<Instruction>(value);
            } else {
                internal_error << "Vector predicated strided load should not be requested if not supported.\n";
            }
        } else {
            if (try_vector_predication_intrinsic("llvm.vp.load", VPResultType(slice_type, 0), slice_lanes, vp_slice_mask,
                                                 {VPArg(vec_ptr, 1, align_bytes)})) {
                load_inst = dyn_cast<Instruction>(value);
            } else {
                if (slice_mask != nullptr) {
                    if (!slice_mask->getType()->isVectorTy()) {
                        slice_mask = create_broadcast(slice_mask, 1);
                    }
                    load_inst = builder->CreateMaskedLoad(slice_type, vec_ptr, llvm::Align(align_bytes), slice_mask);
                } else {
                    load_inst = builder->CreateAlignedLoad(slice_type, vec_ptr, llvm::Align(align_bytes));
                }
            }
        }
        add_tbaa_metadata(load_inst, name, slice_index);
        if (is_streaming) {
            add_streaming_load_metadata(load_inst);
        }
        slices.push_back(load_inst);
    }
    value = concat_vectors(slices);
    return value;
}

Value *CodeGen_LLVM::codegen_dense_vector_load(const Load *load, Value *vpred, bool slice_to_native) {
    const Ramp *ramp = load->index.as<Ramp>();
    internal_assert(ramp && is_const_one(ramp->stride)) << "Should be dense vector load\n";

    return codegen_vector_load(load->type, load->name, ramp->base, load->image, load->param,
                               load->alignment, load->is_streaming, vpred, slice_to_native, nullptr);
}

void CodeGen_LLVM::codegen_predicated_load(const Load *op) {
    const Ramp *ramp = op->index.as<Ramp>();
    const IntImm *stride = ramp ? ramp->stride.as<IntImm>() : nullptr;

    if (ramp && is_const_one(ramp->stride)) {  // Dense vector load
        Value *vpred = codegen(op->predicate);
        value = codegen_dense_vector_load(op, vpred);
    } else if (use_llvm_vp_intrinsics && stride) {  // Case only handled by vector predication, otherwise must scalarize.
        Value *vpred = codegen(op->predicate);
        Value *llvm_stride = codegen(stride);  // Not 1 (dense) as that was caught above.
        value = codegen_vector_load(op->type, op->name, ramp->base, op->image, op->param,
                                    op->alignment, op->is_streaming, vpred, true, llvm_stride);
    } else if (ramp && stride && stride->value == -1) {
        debug(4) << "Predicated dense vector load with stride -1\n\t" << Expr(op) << "\n";

        // Flip the predicate
        Value *vpred = codegen(op->predicate);
        vpred = reverse_vector(vpred);

        // Load the vector and then flip it in-place
        Expr flipped_base = ramp->base - ramp->lanes + 1;
        Expr flipped_stride = make_one(flipped_base.type());
        Expr flipped_index = Ramp::make(flipped_base, flipped_stride, ramp->lanes);
        ModulusRemainder align = op->alignment;
        align = align - (ramp->lanes - 1);

        Expr flipped_load = op->with(flipped_index, const_true(op->type.lanes()), align);

        Value *flipped = codegen_dense_vector_load(flipped_load.as<Load>(), vpred);
        value = reverse_vector(flipped);
    } else if (isa<FixedVectorType>(llvm_type_of(op->type))) {
        // Emit a masked gather rather than scalarizing here. Scalarizing
        // produces a branch per lane, and functions with many wide predicated
        // gathers (e.g. in the tails of vectorized loops) can then spend a
        // very long time in LLVM's mid-level optimizer. The backend either
        // selects a native gather or scalarizes the intrinsic after those
        // passes have run.
        debug(4) << "Predicated vector gather\n\t" << Expr(op) << "\n";
        Value *vpred = codegen(op->predicate);
        Value *vindex = codegen(op->index);
        Value *ptrs = codegen_buffer_pointer(op->name, op->type.element_of(), vindex);
        llvm::Type *vec_type = llvm_type_of(op->type);
        Instruction *gather = builder->CreateMaskedGather(vec_type, ptrs, llvm::Align(op->type.bytes()),
                                                          vpred, Constant::getNullValue(vec_type));
        add_tbaa_metadata(gather, op->name, op->index);
        if (op->is_streaming) {
            add_streaming_load_metadata(gather);
        }
        value = gather;
    } else {  // It's not dense vector load, we need to scalarize it
        Expr load_expr = op->with(op->index, const_true(op->type.lanes()), op->alignment);
        debug(4) << "Scalarize predicated vector load\n\t" << load_expr << "\n";
        Expr pred_load = Call::make(load_expr.type(),
                                    Call::if_then_else,
                                    {op->predicate, load_expr},
                                    Internal::Call::PureIntrinsic);
        value = codegen(pred_load);
    }
}

void CodeGen_LLVM::codegen_atomic_rmw(const Store *op) {
    // TODO: predicated store (see https://github.com/halide/Halide/issues/4298).
    user_assert(is_const_one(op->predicate)) << "Atomic predicated store is not supported.\n";

    // Detect whether we can describe this as an atomic-read-modify-write,
    // otherwise fallback to a compare-and-swap loop.
    // Currently we only test for atomicAdd.
    Expr val_expr = op->value;
    Halide::Type value_type = op->value.type();

    // For atomicAdd, we check if op->value - store[index] is independent of store.
    Expr equiv_load = Load::make(value_type, op->name,
                                 op->index,
                                 Buffer<>(),
                                 op->param,
                                 op->predicate,
                                 op->alignment, false);
    Expr delta = simplify(common_subexpression_elimination(op->value - equiv_load));
    bool is_atomic_add = supports_atomic_add(value_type) && !expr_uses_var(delta, op->name);
    if (is_atomic_add) {
        Value *val = codegen(delta);
        if (value_type.is_scalar()) {
            Value *ptr = codegen_buffer_pointer(op->name,
                                                op->value.type(),
                                                op->index);
            if (value_type.is_float()) {
                builder->CreateAtomicRMW(AtomicRMWInst::FAdd, ptr, val, llvm::MaybeAlign(), AtomicOrdering::Monotonic);
            } else {
                builder->CreateAtomicRMW(AtomicRMWInst::Add, ptr, val, llvm::MaybeAlign(), AtomicOrdering::Monotonic);
            }
        } else {
            Value *index = codegen(op->index);
            // Scalarize vector store.
            for (int i = 0; i < value_type.lanes(); i++) {
                Value *lane = ConstantInt::get(i32_t, i);
                Value *idx = builder->CreateExtractElement(index, lane);
                Value *v = builder->CreateExtractElement(val, lane);
                Value *ptr = codegen_buffer_pointer(op->name, value_type.element_of(), idx);
                if (value_type.is_float()) {
                    builder->CreateAtomicRMW(AtomicRMWInst::FAdd, ptr, v, llvm::MaybeAlign(), AtomicOrdering::Monotonic);
                } else {
                    builder->CreateAtomicRMW(AtomicRMWInst::Add, ptr, v, llvm::MaybeAlign(), AtomicOrdering::Monotonic);
                }
            }
        }
    } else {
        // We want to create the following CAS loop:
        // entry:
        //   %orig = load atomic op->name[op->index]
        //   br label %casloop.start
        // casloop.start:
        //   %cmp = phi [%orig, %entry], [%value_loaded %casloop.start]
        //   %val = ...
        //   %val_success = cmpxchg %ptr, %cmp, %val, monotonic
        //   %val_loaded = extractvalue %val_success, 0
        //   %success = extractvalue %val_success, 1
        //   br %success, label %casloop.end, label %casloop.start
        // casloop.end:
        //
        // %val must be computed from %cmp, not from a fresh load of the
        // location: the cmpxchg only checks that the memory still holds %cmp.
        // Setting active_cas makes visit(const Load *) substitute %cmp for
        // loads of op->name.
        Value *vec_index = nullptr;
        if (!value_type.is_scalar()) {
            // Precompute index for vector store.
            vec_index = codegen(op->index);
        }
        // Scalarize vector store.
        for (int lane_id = 0; lane_id < value_type.lanes(); lane_id++) {
            LLVMContext &ctx = builder->getContext();
            llvm::Function *f = builder->GetInsertBlock()->getParent();
            BasicBlock *loop_bb =
                BasicBlock::Create(ctx, "casloop.start", f);
            // Load the old value for compare and swap test.
            Value *ptr = nullptr;
            Expr lane_index;
            Expr lane_value;
            if (value_type.is_scalar()) {
                lane_index = op->index;
                lane_value = op->value;
                ptr = codegen_buffer_pointer(op->name, value_type, op->index);
            } else {
                lane_index = extract_lane(op->index, lane_id);
                lane_value = extract_lane(op->value, lane_id);
                Value *idx = builder->CreateExtractElement(vec_index, ConstantInt::get(i32_t, lane_id));
                ptr = codegen_buffer_pointer(op->name, value_type.element_of(), idx);
            }
            llvm::Type *load_type = llvm_type_of(value_type.element_of());
            LoadInst *orig = builder->CreateAlignedLoad(load_type, ptr, llvm::Align(value_type.bytes()));
            orig->setOrdering(AtomicOrdering::Monotonic);
            add_tbaa_metadata(orig, op->name, op->index);
            // Explicit fall through from the current block to the cas loop body.
            BasicBlock *entry_bb = builder->GetInsertBlock();
            builder->CreateBr(loop_bb);

            // CAS loop body:
            builder->SetInsertPoint(loop_bb);
            PHINode *cmp = builder->CreatePHI(load_type, 2, "loaded");
            Value *cmp_val = cmp;
            cmp->addIncoming(orig, entry_bb);
            Value *val = nullptr;
            {
                ScopedValue<ActiveCAS> old_cas(active_cas, {op->name, lane_index, cmp});
                val = codegen(lane_value);
            }
            llvm::Type *val_type = val->getType();
            bool need_bit_cast = val_type->isFloatingPointTy();
            if (need_bit_cast) {
                IntegerType *int_type = builder->getIntNTy(val_type->getPrimitiveSizeInBits());
                val = builder->CreateBitCast(val, int_type);
                cmp_val = builder->CreateBitCast(cmp_val, int_type);
            }
            Value *cmpxchg_pair = builder->CreateAtomicCmpXchg(
                ptr, cmp_val, val, llvm::MaybeAlign(), AtomicOrdering::Monotonic, AtomicOrdering::Monotonic);
            Value *val_loaded = builder->CreateExtractValue(cmpxchg_pair, 0, "val_loaded");
            Value *success = builder->CreateExtractValue(cmpxchg_pair, 1, "success");
            if (need_bit_cast) {
                val_loaded = builder->CreateBitCast(val_loaded, val_type);
            }
            cmp->addIncoming(val_loaded, builder->GetInsertBlock());
            BasicBlock *exit_bb =
                BasicBlock::Create(ctx, "casloop.end", f);
            builder->CreateCondBr(success, exit_bb, loop_bb);
            builder->SetInsertPoint(exit_bb);
        }
    }
}

void CodeGen_LLVM::visit(const Call *op) {
    internal_assert(op->is_extern() || op->is_intrinsic())
        << "Can only codegen extern calls and intrinsics\n";

    value = call_overloaded_intrin(op->type, op->name, op->args);
    if (value) {
        return;
    }

    // Some call nodes are actually injected at various stages as a
    // cue for llvm to generate particular ops. In general these are
    // handled in the standard library, but ones with e.g. varying
    // types are handled here.
    if (op->is_intrinsic(Call::debug_to_file)) {
        internal_assert(op->args.size() == 2);
        const StringImm *filename = op->args[0].as<StringImm>();
        internal_assert(filename) << "Malformed debug_to_file node\n";
        // Grab the function from the initial module
        llvm::Function *debug_to_file = module->getFunction("halide_debug_to_file");
        internal_assert(debug_to_file) << "Could not find halide_debug_to_file function in initial module\n";

        // Make the filename a global string constant
        Value *user_context = get_user_context();
        Value *char_ptr = codegen(Expr(filename));
        vector<Value *> args = {user_context, char_ptr};

        Value *buffer = codegen(op->args[1]);
        args.push_back(buffer);

        value = builder->CreateCall(debug_to_file, args);

    } else if (op->is_intrinsic(Call::bitwise_and)) {
        internal_assert(op->args.size() == 2);
        Value *a = codegen(op->args[0]);
        Value *b = codegen(op->args[1]);
        if (!try_vector_predication_intrinsic("llvm.vp.and", llvm_type_of(op->type), op->type.lanes(),
                                              AllEnabledMask(), {VPArg(a, 0), VPArg(b)})) {
            value = builder->CreateAnd(a, b);
        }
    } else if (op->is_intrinsic(Call::bitwise_xor)) {
        internal_assert(op->args.size() == 2);
        Value *a = codegen(op->args[0]);
        Value *b = codegen(op->args[1]);
        if (!try_vector_predication_intrinsic("llvm.vp.xor", llvm_type_of(op->type), op->type.lanes(),
                                              AllEnabledMask(), {VPArg(a, 0), VPArg(b)})) {
            value = builder->CreateXor(a, b);
        }
    } else if (op->is_intrinsic(Call::bitwise_or)) {
        internal_assert(op->args.size() == 2);
        Value *a = codegen(op->args[0]);
        Value *b = codegen(op->args[1]);
        if (!try_vector_predication_intrinsic("llvm.vp.or", llvm_type_of(op->type), op->type.lanes(),
                                              AllEnabledMask(), {VPArg(a, 0), VPArg(b)})) {
            value = builder->CreateOr(a, b);
        }
    } else if (op->is_intrinsic(Call::bitwise_not)) {
        internal_assert(op->args.size() == 1);
        Value *a = codegen(op->args[0]);
        if (!try_vector_predication_intrinsic("llvm.vp.not", llvm_type_of(op->type), op->type.lanes(),
                                              AllEnabledMask(), {VPArg(a, 0)})) {
            value = builder->CreateNot(a);
        }
    } else if (op->is_intrinsic(Call::shift_left)) {
        internal_assert(op->args.size() == 2);
        if (op->args[1].type().is_uint()) {
            Value *a = codegen(op->args[0]);
            Value *b = codegen(op->args[1]);
            if (!try_vector_predication_intrinsic("llvm.vp.shl", llvm_type_of(op->type), op->type.lanes(),
                                                  AllEnabledMask(), {VPArg(a, 0), VPArg(b)})) {
                value = builder->CreateShl(a, b);
            }
        } else {
            value = codegen(lower_signed_shift_left(op->args[0], op->args[1]));
        }
    } else if (op->is_intrinsic(Call::shift_right)) {
        internal_assert(op->args.size() == 2);
        if (op->args[1].type().is_uint()) {
            Value *a = codegen(op->args[0]);
            Value *b = codegen(op->args[1]);
            if (op->type.is_int()) {
                if (!try_vector_predication_intrinsic("llvm.vp.ashr", llvm_type_of(op->type), op->type.lanes(),
                                                      AllEnabledMask(), {VPArg(a, 0), VPArg(b)})) {
                    value = builder->CreateAShr(a, b);
                }
            } else {
                if (!try_vector_predication_intrinsic("llvm.vp.lshr", llvm_type_of(op->type), op->type.lanes(),
                                                      AllEnabledMask(), {VPArg(a, 0), VPArg(b)})) {
                    value = builder->CreateLShr(a, b);
                }
            }
        } else {
            value = codegen(lower_signed_shift_right(op->args[0], op->args[1]));
        }
    } else if (op->is_intrinsic(Call::abs)) {
        internal_assert(op->args.size() == 1);
        // Generate select(x >= 0, x, -x) instead
        string x_name = unique_name('x');
        Expr x = Variable::make(op->args[0].type(), x_name);
        value = codegen(Let::make(x_name, op->args[0], select(x >= 0, x, -x)));
    } else if (op->is_intrinsic(Call::absd)) {
        internal_assert(op->args.size() == 2);
        Expr a = op->args[0];
        Expr b = op->args[1];
        string a_name = unique_name('a');
        string b_name = unique_name('b');
        Expr a_var = Variable::make(op->args[0].type(), a_name);
        Expr b_var = Variable::make(op->args[1].type(), b_name);
        Expr cond = a_var < b_var;
        // Cast to unsigned because we want wrapping semantics on the subtract
        // in the signed case.
        a_var = cast(op->type, a_var);
        b_var = cast(op->type, b_var);
        codegen(Let::make(a_name, op->args[0],
                          Let::make(b_name, op->args[1],
                                    Select::make(cond, b_var - a_var, a_var - b_var))));
    } else if (op->is_intrinsic(Call::div_round_to_zero)) {
        // See if we can rewrite it to something faster (e.g. a shift)
        Expr e = lower_int_uint_div(op->args[0], op->args[1], /** round to zero */ true);
        if (!e.as<Call>()) {
            codegen(e);
            return;
        }
        internal_assert(op->args.size() == 2);
        Value *a = codegen(op->args[0]);
        Value *b = codegen(op->args[1]);
        if (op->type.is_int()) {
            value = builder->CreateSDiv(a, b);
        } else if (op->type.is_uint()) {
            value = builder->CreateUDiv(a, b);
        } else {
            internal_error << "div_round_to_zero of non-integer type.\n";
        }
    } else if (op->is_intrinsic(Call::mod_round_to_zero)) {
        internal_assert(op->args.size() == 2);
        Value *a = codegen(op->args[0]);
        Value *b = codegen(op->args[1]);
        if (op->type.is_int()) {
            value = builder->CreateSRem(a, b);
        } else if (op->type.is_uint()) {
            value = builder->CreateURem(a, b);
        } else {
            internal_error << "mod_round_to_zero of non-integer type.\n";
        }
    } else if (op->is_intrinsic(Call::lerp)) {
        internal_assert(op->args.size() == 3);
        // If we need to upgrade the type, do the entire lerp in the
        // upgraded type for better precision.
        // TODO: This might be surprising behavior?
        Type t = upgrade_type_for_arithmetic(op->type);
        Type wt = upgrade_type_for_arithmetic(op->args[2].type());
        Expr e = lower_lerp(op->type,
                            cast(t, op->args[0]),
                            cast(t, op->args[1]),
                            cast(wt, op->args[2]),
                            target);
        codegen(e);
    } else if (op->is_intrinsic(Call::popcount)) {
        internal_assert(op->args.size() == 1);
        std::vector<llvm::Type *> arg_type(1);
        arg_type[0] = llvm_type_of(op->args[0].type());
        llvm::Function *fn = llvm::Intrinsic::getOrInsertDeclaration(module.get(), llvm::Intrinsic::ctpop, arg_type);
        Value *a = codegen(op->args[0]);
        CallInst *call = builder->CreateCall(fn, a);
        value = call;
    } else if (op->is_intrinsic(Call::count_leading_zeros) ||
               op->is_intrinsic(Call::count_trailing_zeros)) {
        internal_assert(op->args.size() == 1);
        std::vector<llvm::Type *> arg_type(1);
        arg_type[0] = llvm_type_of(op->args[0].type());
        llvm::Function *fn = llvm::Intrinsic::getOrInsertDeclaration(module.get(),
                                                                     (op->is_intrinsic(Call::count_leading_zeros)) ? llvm::Intrinsic::ctlz : llvm::Intrinsic::cttz,
                                                                     arg_type);
        llvm::Value *is_const_zero_poison = llvm::ConstantInt::getFalse(*context);
        llvm::Value *args[2] = {codegen(op->args[0]), is_const_zero_poison};
        CallInst *call = builder->CreateCall(fn, args);
        value = call;
    } else if (op->is_intrinsic(Call::return_second)) {
        internal_assert(op->args.size() == 2);
        codegen(op->args[0]);
        value = codegen(op->args[1]);
    } else if (op->is_intrinsic(Call::if_then_else)) {
        Expr cond = op->args[0];
        if (const Broadcast *b = cond.as<Broadcast>()) {
            cond = b->value;
        }
        if (cond.type().is_vector()) {
            scalarize(op);
        } else {

            internal_assert(op->args.size() == 2 || op->args.size() == 3);

            BasicBlock *true_bb = BasicBlock::Create(*context, "true_bb", function);
            BasicBlock *false_bb = BasicBlock::Create(*context, "false_bb", function);
            BasicBlock *after_bb = BasicBlock::Create(*context, "after_bb", function);
            Value *c = codegen(cond);
            if (c->getType() != i1_t) {
                c = builder->CreateIsNotNull(c);
            }
            builder->CreateCondBr(c, true_bb, false_bb);
            builder->SetInsertPoint(true_bb);
            Value *true_value = codegen(op->args[1]);
            builder->CreateBr(after_bb);
            BasicBlock *true_pred = builder->GetInsertBlock();

            builder->SetInsertPoint(false_bb);
            Value *false_value = codegen(op->args.size() == 3 ? op->args[2] : make_zero(op->type));
            builder->CreateBr(after_bb);
            BasicBlock *false_pred = builder->GetInsertBlock();

            builder->SetInsertPoint(after_bb);
            PHINode *phi = builder->CreatePHI(true_value->getType(), 2);
            phi->addIncoming(true_value, true_pred);
            phi->addIncoming(false_value, false_pred);

            value = phi;
        }
    } else if (op->is_intrinsic(Call::round)) {
        value = call_overloaded_intrin(op->type, "roundeven", op->args);
        if (!value) {
            debug(2) << "llvm.roundeven intrinsic not available (Is FP16 enabled?). Using fallback instead.\n";
            value = codegen(lower_round_to_nearest_ties_to_even(op->args[0]));
        }
    } else if (op->is_intrinsic(Call::require)) {
        internal_assert(op->args.size() == 3);
        Expr cond = op->args[0];
        if (cond.type().is_vector()) {
            scalarize(op);
        } else {
            Value *c = codegen(cond);
            create_assertion(c, op->args[2]);
            value = codegen(op->args[1]);
        }
    } else if (op->is_intrinsic(Call::make_struct)) {
        if (op->type.is_vector()) {
            // Make a vector of pointers to distinct structs
            scalarize(op);
        } else if (op->args.empty()) {
            // Empty structs can be emitted for arrays of size zero
            // (e.g. the shape of a zero-dimensional buffer). We
            // generate a null in this situation. */
            value = ConstantPointerNull::get(ptr_t);
        } else {
            // Codegen each element.
            bool all_same_type = true;
            vector<llvm::Value *> args(op->args.size());
            vector<llvm::Type *> types(op->args.size());
            for (size_t i = 0; i < op->args.size(); i++) {
                Expr e = op->args[i];
                args[i] = codegen(op->args[i]);
                if (e.type().is_vector() && isa<ScalableVectorType>(args[i]->getType())) {
                    // Use FixedSizedVector type for now, due to the alignment limitation of llvm
                    llvm::Type *elt = llvm_type_of(e.type().element_of());
                    types[i] = get_vector_type(elt, e.type().lanes(), VectorTypeConstraint::Fixed);
                } else {
                    types[i] = args[i]->getType();
                }
                all_same_type &= (types[0] == types[i]);
            }

            // Use either a single scalar, a fixed-size array, or a
            // struct. The struct type would always be correct, but
            // the array or scalar type produce slightly simpler IR.
            if (args.size() == 1) {
                value = create_alloca_at_entry(types[0], 1);
                builder->CreateStore(args[0], value);
            } else {
                llvm::Type *aggregate_t = (all_same_type ? (llvm::Type *)ArrayType::get(types[0], types.size()) : (llvm::Type *)llvm::StructType::get(*context, types));

                value = create_alloca_at_entry(aggregate_t, 1);
                struct_type_recovery[value] = aggregate_t;
                for (size_t i = 0; i < args.size(); i++) {
                    Value *elem_ptr = builder->CreateConstInBoundsGEP2_32(aggregate_t, value, 0, i);
                    builder->CreateStore(args[i], elem_ptr);
                }
            }
        }
    } else if (op->is_intrinsic(Call::load_typed_struct_member)) {
        // Given a void * instance of a typed struct, an in-scope prototype
        // struct of the same type, and the index of a slot, load the value of
        // that slot.
        //
        // It is assumed that the slot index is valid for the given typed struct.
        //
        // TODO: this comment is replicated in CodeGen_LLVM and should be updated there too.
        // TODO: https://github.com/halide/Halide/issues/6468
        internal_assert(op->args.size() == 3);
        llvm::Value *struct_instance = codegen(op->args[0]);
        llvm::Value *struct_prototype = codegen(op->args[1]);

        auto index = as_const_int(op->args[2]);

        // make_struct can use a fixed-size struct, an array type, or a scalar
        llvm::Type *pointee_type;
        auto iter = struct_type_recovery.find(struct_prototype);
        if (iter != struct_type_recovery.end()) {
            pointee_type = iter->second;
        } else {
            pointee_type = llvm_type_of(op->type);
        }
        llvm::StructType *struct_type = llvm::dyn_cast<llvm::StructType>(pointee_type);
        llvm::Type *array_type = llvm::dyn_cast<llvm::ArrayType>(pointee_type);
        if (struct_type || array_type) {
            internal_assert(index);
            llvm::Value *gep = CreateInBoundsGEP(builder.get(), pointee_type, struct_instance,
                                                 {ConstantInt::get(i32_t, 0),
                                                  ConstantInt::get(i32_t, (int)*index)});
            llvm::Type *result_type = struct_type ? struct_type->getElementType(*index) : array_type->getArrayElementType();
            value = builder->CreateLoad(result_type, gep);
        } else {
            // The struct is actually just a scalar
            internal_assert(!index || *index == 0);
            value = builder->CreateLoad(pointee_type, struct_instance);
        }
    } else if (op->is_intrinsic(Call::get_user_context)) {
        internal_assert(op->args.empty());
        value = get_user_context();
    } else if (op->is_intrinsic(Call::saturating_add) || op->is_intrinsic(Call::saturating_sub)) {
        internal_assert(op->args.size() == 2);

        // Try to fold the vector reduce for a call to saturating_add
        const bool folded = op->is_intrinsic(Call::saturating_add) && try_to_fold_vector_reduce<Call>(op->args[0], op->args[1]);

        if (!folded) {
            std::string intrin;
            if (op->type.is_int()) {
                intrin = "llvm.s";
            } else {
                internal_assert(op->type.is_uint());
                intrin = "llvm.u";
            }
            if (op->is_intrinsic(Call::saturating_add)) {
                intrin += "add.sat.";
            } else {
                internal_assert(op->is_intrinsic(Call::saturating_sub));
                intrin += "sub.sat.";
            }
            if (op->type.lanes() > 1) {
                int lanes = op->type.lanes();
                llvm::Type *llvm_type = llvm_type_of(op->type);
                if (isa<ScalableVectorType>(llvm_type)) {
                    internal_assert((effective_vscale != 0) && ((lanes % effective_vscale) == 0));
                    intrin += "nx";
                    lanes /= effective_vscale;
                }
                intrin += "v" + std::to_string(lanes);
            }
            intrin += "i" + std::to_string(op->type.bits());
            value = call_intrin(op->type, op->type.lanes(), intrin, op->args);
        }
    } else if (op->is_intrinsic(Call::stringify)) {
        internal_assert(!op->args.empty());

        if (op->type.is_vector()) {
            scalarize(op);
        } else {

            // Compute the maximum possible size of the message.
            int buf_size = 1;  // One for the terminating zero.
            for (const auto &arg : op->args) {
                Type t = arg.type();
                if (arg.as<StringImm>()) {
                    buf_size += arg.as<StringImm>()->value.size();
                } else if (t.is_int() || t.is_uint()) {
                    buf_size += 19;  // 2^64 = 18446744073709551616
                } else if (t.is_float()) {
                    if (t.bits() == 32) {
                        buf_size += 47;  // %f format of max negative float
                    } else {
                        buf_size += 14;  // Scientific notation with 6 decimal places.
                    }
                } else if (t == type_of<halide_buffer_t *>()) {
                    // Not a strict upper bound (there isn't one), but ought to be enough for most buffers.
                    buf_size += 512;
                } else {
                    internal_assert(t.is_handle());
                    buf_size += 18;  // 0x0123456789abcdef
                }
            }
            // Round up to a multiple of 16 bytes.
            buf_size = ((buf_size + 15) / 16) * 16;

            // Clamp to at most 8k.
            buf_size = std::min(8 * 1024, buf_size);

            // Allocate a stack array to hold the message.
            llvm::Value *buf = create_alloca_at_entry(i8_t, buf_size);

            llvm::Value *dst = buf;
            llvm::Value *buf_end = CreateConstGEP1_32(builder.get(), i8_t, buf, buf_size);

            llvm::Function *append_string = module->getFunction("halide_string_to_string");
            llvm::Function *append_int64 = module->getFunction("halide_int64_to_string");
            llvm::Function *append_uint64 = module->getFunction("halide_uint64_to_string");
            llvm::Function *append_double = module->getFunction("halide_double_to_string");
            llvm::Function *append_pointer = module->getFunction("halide_pointer_to_string");
            llvm::Function *append_buffer = module->getFunction("halide_buffer_to_string");

            internal_assert(append_string);
            internal_assert(append_int64);
            internal_assert(append_uint64);
            internal_assert(append_double);
            internal_assert(append_pointer);
            internal_assert(append_buffer);

            for (const auto &arg : op->args) {
                const StringImm *s = arg.as<StringImm>();
                Type t = arg.type();
                internal_assert(t.lanes() == 1);
                vector<Value *> call_args(2);
                call_args[0] = dst;
                call_args[1] = buf_end;

                if (s) {
                    call_args.push_back(codegen(arg));
                    dst = builder->CreateCall(append_string, call_args);
                } else if (t.is_bool()) {
                    Value *a = codegen(arg);
                    Value *t = codegen(StringImm::make("true"));
                    Value *f = codegen(StringImm::make("false"));
                    call_args.push_back(builder->CreateSelect(a, t, f));
                    dst = builder->CreateCall(append_string, call_args);
                } else if (t.is_int()) {
                    call_args.push_back(codegen(Cast::make(Int(64), arg)));
                    call_args.push_back(ConstantInt::get(i32_t, 1));
                    dst = builder->CreateCall(append_int64, call_args);
                } else if (t.is_uint()) {
                    call_args.push_back(codegen(Cast::make(UInt(64), arg)));
                    call_args.push_back(ConstantInt::get(i32_t, 1));
                    dst = builder->CreateCall(append_uint64, call_args);
                } else if (t.is_float()) {
                    call_args.push_back(codegen(Cast::make(Float(64), arg)));
                    // Use scientific notation for doubles
                    call_args.push_back(ConstantInt::get(i32_t, t.bits() == 64 ? 1 : 0));
                    dst = builder->CreateCall(append_double, call_args);
                } else if (t == type_of<halide_buffer_t *>()) {
                    Value *buf = codegen(arg);
                    call_args.push_back(buf);
                    dst = builder->CreateCall(append_buffer, call_args);
                } else {
                    internal_assert(t.is_handle());
                    Value *ptr = codegen(arg);
                    call_args.push_back(ptr);
                    dst = builder->CreateCall(append_pointer, call_args);
                }
            }
            if (get_target().has_feature(Target::MSAN)) {
                // Note that we mark the entire buffer as initialized;
                // it would be more accurate to just mark (dst - buf)
                llvm::Function *annotate = module->getFunction("halide_msan_annotate_memory_is_initialized");
                vector<Value *> annotate_args(3);
                annotate_args[0] = get_user_context();
                annotate_args[1] = buf;
                annotate_args[2] = codegen(Cast::make(Int(64), buf_size));
                builder->CreateCall(annotate, annotate_args);
            }
            value = buf;
        }
    } else if (op->is_intrinsic(Call::memoize_expr)) {
        // Used as an annotation for caching, should be invisible to
        // codegen. Ignore arguments beyond the first as they are only
        // used in the cache key.
        internal_assert(!op->args.empty());
        value = codegen(op->args[0]);
    } else if (op->is_intrinsic(Call::alloca)) {
        // The argument is the number of bytes. For now it must be
        // const, or a call to size_of_halide_buffer_t.
        internal_assert(op->args.size() == 1);

        // We can generate slightly cleaner IR with fewer alignment
        // restrictions if we recognize the most common types we
        // expect to get alloca'd.
        const Call *call = op->args[0].as<Call>();
        auto sz = as_const_int(op->args[0]);
        if (op->type == type_of<struct halide_buffer_t *>() &&
            call && call->is_intrinsic(Call::size_of_halide_buffer_t)) {
            value = create_alloca_at_entry(halide_buffer_t_type, 1);
        } else if (op->type == type_of<struct halide_semaphore_t *>() &&
                   semaphore_t_type != nullptr &&
                   sz && *sz == 16) {
            value = create_alloca_at_entry(semaphore_t_type, 1);
        } else {
            internal_assert(sz);
            if (op->type == type_of<struct halide_dimension_t *>()) {
                value = create_alloca_at_entry(dimension_t_type, *sz / sizeof(halide_dimension_t));
            } else {
                // Just use an i8* and make the users bitcast it.
                value = create_alloca_at_entry(i8_t, *sz);
            }
        }
    } else if (op->is_intrinsic(Call::register_destructor)) {
        internal_assert(op->args.size() == 2);
        const StringImm *fn = op->args[0].as<StringImm>();
        internal_assert(fn);
        llvm::Function *f = module->getFunction(fn->value);
        if (!f) {
            llvm::Type *arg_types[] = {ptr_t, ptr_t};
            FunctionType *func_t = FunctionType::get(void_t, arg_types, false);
            f = llvm::Function::Create(func_t, llvm::Function::ExternalLinkage, fn->value, module.get());
            f->setCallingConv(CallingConv::C);
        }
        internal_assert(op->args[1].type().is_handle());
        Value *arg = codegen(op->args[1]);
        value = register_destructor(f, arg, Always);
    } else if (op->is_intrinsic(Call::call_cached_indirect_function)) {
        // Arguments to call_cached_indirect_function are of the form
        //
        //    cond_1, "sub_function_name_1",
        //    cond_2, "sub_function_name_2",
        //    ...
        //    cond_N, "sub_function_name_N"
        //
        // Unlike standard boolean conditions, these evaluate to one of four integer states:
        //    0: Stable False   (Skip this function, try the next one)
        //    1: Stable True    (Use this function, and cache the result)
        //    2: Volatile False (Skip this function, but disable caching)
        //    3: Volatile True  (Use this function, but disable caching)
        //
        // This will generate code that corresponds (roughly) to
        //
        //    static FunctionPtr cached_f = nullptr;
        //    if (cached_f != nullptr) return cached_f(args);
        //
        //    FunctionPtr selected_f = nullptr;
        //    bool should_cache = true;
        //
        //    int c1 = cond_1;
        //    if (c1 == 2 || c1 == 3) should_cache = false;
        //    if (c1 == 1 || c1 == 3) {
        //        selected_f = sub_function_name_1;
        //    } else {
        //        int c2 = cond_2;
        //        if (c2 == 2 || c2 == 3) should_cache = false;
        //        if (c2 == 1 || c2 == 3) {
        //            selected_f = sub_function_name_2;
        //        } else {
        //            ...
        //        }
        //    }
        //
        //    if (should_cache) cached_f = selected_f;
        //    return selected_f(args);
        //
        // i.e.: the conditions conceptually evaluate *in order*; the first one
        // evaluating to True (1 or 3) will have its corresponding function selected.
        // However, if the selected condition is Volatile True (3), or if *any*
        // preceding skipped condition evaluated to Volatile False (2), the
        // caching mechanism is bypassed for the current invocation.
        //
        // (Note: In the actual emitted LLVM IR, all conditions are evaluated
        // unconditionally using `select` instructions to avoid basic-block explosion,
        // but the semantic result is identical to short-circuiting.)
        //
        // The final condition (cond_N) must evaluate to a constant Stable True (1)
        // value (so that the final function will be selected and cached if all others
        // fail); failure to do so will cause unpredictable results.
        //
        // There is currently no way to clear the cached function pointer manually.
        //
        // It is assumed/required that all of the conditions are side-effect free.
        // Conditions returning 0 or 1 must be "pure" (evaluating to the same value
        // across multiple evaluations within a given runtime environment), while
        // conditions returning 2 or 3 are expected to be dynamic/volatile.
        //
        // It is assumed/required that all of the sub-functions have arguments
        // (and return values) that are identical to those of this->function.
        //
        // Note that we require >= 4 arguments: fewer would imply
        // only one condition+function pair, which is pointless to use
        // (the function should always be called directly).
        //
        internal_assert(op->args.size() >= 4);
        internal_assert(!(op->args.size() & 1));

        // Gather information we need about each function.
        struct SubFn {
            llvm::Function *fn;
            llvm::GlobalValue *fn_ptr;
            Expr cond;
        };
        vector<SubFn> sub_fns;
        for (size_t i = 0; i < op->args.size(); i += 2) {
            const string sub_fn_name = op->args[i + 1].as<StringImm>()->value;
            string extern_sub_fn_name = sub_fn_name;
            llvm::Function *sub_fn = module->getFunction(sub_fn_name);
            if (!sub_fn) {
                extern_sub_fn_name = get_mangled_names(sub_fn_name,
                                                       LinkageType::External,
                                                       NameMangling::Default,
                                                       current_function_args,
                                                       get_target())
                                         .extern_name;
                debug(1) << "Did not find function " << sub_fn_name
                         << ", assuming extern \"C\" " << extern_sub_fn_name << "\n";
                vector<llvm::Type *> arg_types;
                for (const auto &arg : function->args()) {
                    arg_types.push_back(arg.getType());
                }
                llvm::Type *result_type = llvm_type_of(upgrade_type_for_argument_passing(op->type));
                FunctionType *func_t = FunctionType::get(result_type, arg_types, false);
                sub_fn = llvm::Function::Create(func_t, llvm::Function::ExternalLinkage,
                                                extern_sub_fn_name, module.get());
                sub_fn->setCallingConv(CallingConv::C);
            }

            llvm::GlobalValue *sub_fn_ptr = module->getNamedValue(extern_sub_fn_name);
            if (!sub_fn_ptr) {
                debug(1) << "Did not find function ptr " << extern_sub_fn_name << ", assuming extern \"C\".\n";
                sub_fn_ptr = new GlobalVariable(*module, sub_fn->getType(),
                                                /*isConstant*/ true, GlobalValue::ExternalLinkage,
                                                /*initializer*/ nullptr, extern_sub_fn_name);
            }
            auto cond = op->args[i];
            sub_fns.push_back({sub_fn, sub_fn_ptr, cond});
        }

        // Create a null-initialized global to track this object.
        auto *const base_fn = sub_fns.back().fn;
        const string global_name = unique_name(base_fn->getName().str() + "_indirect_fn_ptr");
        GlobalVariable *global = new GlobalVariable(
            *module,
            base_fn->getType(),
            /*isConstant*/ false,
            GlobalValue::PrivateLinkage,
            ConstantPointerNull::get(base_fn->getType()),
            global_name);
        LoadInst *loaded_value = builder->CreateLoad(base_fn->getType(), global);

        BasicBlock *global_inited_bb = BasicBlock::Create(*context, "global_inited_bb", function);
        BasicBlock *global_not_inited_bb = BasicBlock::Create(*context, "global_not_inited_bb", function);
        BasicBlock *call_fn_bb = BasicBlock::Create(*context, "call_fn_bb", function);

        // Only init the global if not already inited.
        //
        // Note that we deliberately do not attempt to make this threadsafe via (e.g.) mutexes;
        // the requirements of the conditions above mean that multiple writes *should* only
        // be able to re-write the same value, which is harmless for our purposes, and
        // avoiding such code simplifies and speeds the resulting code.
        //
        // (Note that if we ever need to add a way to clear the cached function pointer,
        // we may need to reconsider this, to avoid amusingly horrible race conditions.)
        builder->CreateCondBr(builder->CreateIsNotNull(loaded_value),
                              global_inited_bb, global_not_inited_bb, very_likely_branch);

        // Build the not-already-inited case
        builder->SetInsertPoint(global_not_inited_bb);
        Value *selected_value = nullptr;
        // Keep track of whether any of the results was marked as a non-cacheable value (2 or 3).
        Value *should_cache = builder->getInt1(true);
        for (const auto &sub_fn : reverse_view(sub_fns)) {
            if (!selected_value) {
                selected_value = sub_fn.fn_ptr;
            } else {
                Value *c = codegen(sub_fn.cond);
                Value *c_ext = builder->CreateZExtOrTrunc(c, builder->getInt32Ty());
                // Check the lower bit: 0:no or 1:yes
                Value *is_true = builder->CreateICmpNE(
                    builder->CreateAnd(c_ext, builder->getInt32(1)),
                    builder->getInt32(0));
                // Check the upper bit: 0:cacheable or 1:volatile
                Value *is_volatile = builder->CreateICmpNE(
                    builder->CreateAnd(c_ext, builder->getInt32(2)),
                    builder->getInt32(0));

                // Update the selected function to the current one under test, as it passes
                // the test, and is earlier in the list.
                selected_value = builder->CreateSelect(is_true, sub_fn.fn_ptr, selected_value);

                // Update should_cache.
                Value *stable_true = builder->CreateAnd(is_true, builder->CreateNot(is_volatile));
                Value *new_should_cache = builder->CreateSelect(stable_true, builder->getInt1(true), should_cache);
                should_cache = builder->CreateSelect(is_volatile, builder->getInt1(false), new_should_cache);
            }
        }
        // Create a basic block for storing
        BasicBlock *store_bb = BasicBlock::Create(*context, "store_bb", function);
        builder->CreateCondBr(should_cache, store_bb, call_fn_bb);

        // Build the store bb
        builder->SetInsertPoint(store_bb);
        builder->CreateStore(selected_value, global);
        builder->CreateBr(call_fn_bb);

        // Just an incoming edge for the Phi node
        builder->SetInsertPoint(global_inited_bb);
        builder->CreateBr(call_fn_bb);

        builder->SetInsertPoint(call_fn_bb);
        PHINode *phi = builder->CreatePHI(selected_value->getType(), 3);
        phi->addIncoming(selected_value, global_not_inited_bb);  // Selected it, but not cached it.
        phi->addIncoming(selected_value, store_bb);              // Selected and cached it.
        phi->addIncoming(loaded_value, global_inited_bb);        // It was already cached.

        std::vector<llvm::Value *> call_args;
        for (auto &arg : function->args()) {
            call_args.push_back(&arg);
        }

        llvm::CallInst *call = builder->CreateCall(base_fn->getFunctionType(), phi, call_args);
        value = call;
    } else if (op->is_intrinsic(Call::prefetch)) {
        user_assert((op->args.size() == 4) && is_const_one(op->args[2]))
            << "Only prefetch of 1 cache line is supported.\n";

        const Expr &base_address = op->args[0];
        const Expr &base_offset = op->args[1];
        // const Expr &extent0 = op->args[2];  // unused
        // const Expr &stride0 = op->args[3];  // unused

        llvm::Function *prefetch_fn = module->getFunction("_halide_prefetch");
        internal_assert(prefetch_fn);

        vector<llvm::Value *> args;
        args.push_back(codegen_buffer_pointer(codegen(base_address), op->type, base_offset));
        // The first argument is a pointer, which has type i8*. We
        // need to cast the argument, which might be a pointer to a
        // different type.
        llvm::Type *ptr_type = prefetch_fn->getFunctionType()->params()[0];
        args[0] = builder->CreateBitCast(args[0], ptr_type);

        builder->CreateCall(prefetch_fn, args);

        // Prefetch evaluates to zero of the prefetched type.
        value = codegen(make_zero(op->type));
    } else if (op->is_intrinsic(Call::signed_integer_overflow)) {
        user_error << "Signed integer overflow occurred during constant-folding. Signed"
                      " integer overflow for int32 and int64 is undefined behavior in"
                      " Halide.\n";
    } else if (op->is_intrinsic(Call::undef)) {
        user_error << "undef not eliminated before code generation. Please report this as a Halide bug.\n";
    } else if (op->is_intrinsic(Call::size_of_halide_buffer_t)) {
        const llvm::DataLayout &d = module->getDataLayout();
        value = ConstantInt::get(i32_t, (int)d.getTypeAllocSize(halide_buffer_t_type));
    } else if (op->is_intrinsic(Call::stream_store_fence)) {
        emit_streaming_store_fence();
        value = ConstantInt::get(i32_t, 0);
    } else if (op->is_strict_float_intrinsic()) {
        // Evaluate the args first outside the strict scope, as they may use
        // non-strict operations.
        std::vector<Expr> new_args(op->args.size());
        std::vector<std::string> to_pop;
        for (size_t i = 0; i < op->args.size(); i++) {
            const Expr &arg = op->args[i];
            if (arg.as<Variable>() || is_const(arg)) {
                new_args[i] = arg;
            } else {
                std::string name = unique_name('t');
                sym_push(name, codegen(arg));
                to_pop.push_back(name);
                new_args[i] = Variable::make(arg.type(), name);
            }
        }

        {
            ScopedValue<bool> old_in_strict_float(in_strict_float, true);
            if (op->is_intrinsic(Call::strict_fma)) {
                if (op->type.is_float() && op->type.bits() <= 16 &&
                    upgrade_type_for_arithmetic(op->type) != op->type) {
                    // For (b)float16 and below, doing the fma as a
                    // double-precision fma is exact and is what llvm does. A
                    // double has enough bits of precision such that the add in
                    // the fma has no rounding error in the cases where the fma
                    // is going to return a finite float16. We do this
                    // legalization manually so that we can use our custom
                    // vectorizable float16 casts instead of letting llvm call
                    // library functions.
                    Type wide_t = Float(64, op->type.lanes());
                    for (Expr &e : new_args) {
                        e = cast(wide_t, e);
                    }
                    Expr equiv = Call::make(wide_t, op->name, new_args, op->call_type);
                    equiv = cast(op->type, equiv);
                    value = codegen(equiv);
                } else {
                    std::string name = "llvm.fma" + mangle_llvm_type(llvm_type_of(op->type));
                    value = call_intrin(op->type, op->type.lanes(), name, new_args);
                }
            } else {
                // Lower to something other than a call node
                Expr call = Call::make(op->type, op->name, new_args, op->call_type);
                value = codegen(unstrictify_float(call.as<Call>()));
            }
        }

        for (const auto &s : to_pop) {
            sym_pop(s);
        }

    } else if (is_float16_transcendental(op) && !supports_call_as_float16(op)) {
        value = codegen(lower_float16_transcendental_to_float32_equivalent(op));
    } else if (op->is_intrinsic(Call::mux)) {
        value = codegen(lower_mux(op));
    } else if (op->is_intrinsic(Call::dynamic_shuffle)) {
        // Targets with table-lookup instructions handle this themselves.
        // Lower the generic fallback through memory (a private constant array
        // global for constant tables, or an entry-block stack array otherwise)
        // rather than emitting variable-index extractelement, which hits LLVM
        // SelectionDAG legalization assertions on narrow vector types (e.g.,
        // <4 x i8> on AArch64 without NEON or with SME2).
        internal_assert(op->args.size() == 4);
        Value *table = codegen(op->args[0]);
        Value *index = codegen(op->args[1]);
        if (auto *vec_ty = dyn_cast<VectorType>(table->getType())) {
            llvm::Type *elem_ty = vec_ty->getElementType();
            const bool bool_elems = elem_ty->isIntegerTy(1);
            llvm::Type *store_elem_ty = bool_elems ? i8_t : elem_ty;
            llvm::Type *store_ty = VectorType::get(store_elem_ty, vec_ty->getElementCount());
            Value *store_val = bool_elems ? builder->CreateZExt(table, store_ty) : table;
            const llvm::Align elem_align = module->getDataLayout().getABITypeAlign(store_elem_ty);

            Value *table_ptr = nullptr;
            if (auto *c = dyn_cast<Constant>(store_val);
                c && !isa<ScalableVectorType>(store_ty)) {
                const int n = op->args[0].type().lanes();
                vector<Constant *> elems;
                elems.reserve(n);
                bool all_const = true;
                for (int i = 0; i < n; i++) {
                    Constant *e = c->getAggregateElement((unsigned)i);
                    if (!e) {
                        all_const = false;
                        break;
                    }
                    elems.push_back(e);
                }
                if (all_const) {
                    llvm::ArrayType *arr_ty = ArrayType::get(store_elem_ty, n);
                    auto *gv = new GlobalVariable(
                        *module, arr_ty, /*isConstant=*/true,
                        GlobalValue::PrivateLinkage, ConstantArray::get(arr_ty, elems),
                        "dynamic_shuffle_table");
                    gv->setUnnamedAddr(GlobalValue::UnnamedAddr::Global);
                    gv->setAlignment(elem_align);
                    table_ptr = gv;
                }
            }
            if (!table_ptr) {
                if (isa<ScalableVectorType>(store_ty)) {
                    table_ptr = create_alloca_at_entry(store_ty, 1, /*zero_initialize=*/false, "dynamic_shuffle_table");
                } else {
                    table_ptr = create_alloca_at_entry(store_elem_ty, op->args[0].type().lanes(), /*zero_initialize=*/false, "dynamic_shuffle_table");
                }
                builder->CreateStore(store_val, table_ptr)->setAlignment(elem_align);
            }

            llvm::Type *idx_ty = module->getDataLayout().getIndexType(table_ptr->getType());
            const bool is_signed = op->args[1].type().is_int();
            auto load_elem = [&](Value *lane_idx) -> Value * {
                Value *gep_idx = builder->CreateIntCast(lane_idx, idx_ty, is_signed);
                Value *ptr = CreateInBoundsGEP(builder.get(), store_elem_ty, table_ptr, {gep_idx});
                LoadInst *ld = builder->CreateLoad(store_elem_ty, ptr);
                ld->setAlignment(elem_align);
                return bool_elems ? builder->CreateTrunc(ld, i1_t) : static_cast<Value *>(ld);
            };

            if (op->type.is_scalar()) {
                value = load_elem(index);
            } else {
                value = PoisonValue::get(llvm_type_of(op->type));
                for (int i = 0; i < op->type.lanes(); i++) {
                    Value *idx = builder->CreateExtractElement(index, (uint64_t)i);
                    value = builder->CreateInsertElement(value, load_elem(idx), (uint64_t)i);
                }
            }
        } else {
            // Degenerate 1-element scalar table.
            value = op->type.is_scalar() ? table : create_broadcast(table, op->type.lanes());
        }
    } else if (op->is_intrinsic(Call::extract_bits)) {
        value = codegen(lower_extract_bits(op));
    } else if (op->is_intrinsic(Call::concat_bits)) {
        value = codegen(lower_concat_bits(op));
    } else if (op->is_intrinsic(Call::get_runtime_vscale)) {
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
            Value *ret = builder->CreateVScale(i32_t);
            builder->CreateRet(ret);

            // To avoid vscale_range(n,n) added in CodeGen_Internal
            fn->addFnAttr(llvm::Attribute::getWithVScaleRangeArgs(*context, 1, 16));
            fn->addFnAttr(llvm::Attribute::NoInline);
            internal_assert(!verifyFunction(*fn, &llvm::errs()));
        }
        value = builder->CreateCall(fn, {});
    } else if (op->is_intrinsic()) {
        Expr lowered = lower_intrinsic(op);
        if (!lowered.defined()) {
            internal_error << "Unknown intrinsic " << op->name;
        }
        value = codegen(lowered);
    } else if (op->call_type == Call::PureExtern && op->name == "pow_f32") {
        internal_assert(op->args.size() == 2);
        Expr x = op->args[0];
        Expr y = op->args[1];
        Halide::Expr abs_x_pow_y = Internal::halide_exp(Internal::halide_log(abs(x)) * y);
        Halide::Expr nan_expr = Call::make(x.type(), "nan_f32", {}, Call::PureExtern);
        Expr iy = floor(y);
        Expr one = make_one(x.type());
        Expr zero = make_zero(x.type());
        Expr e = select(x > 0, abs_x_pow_y,        // Strictly positive x
                        y == 0.0f, one,            // x^0 == 1
                        x == 0.0f, zero,           // 0^y == 0
                        y != iy, nan_expr,         // negative x to a non-integer power
                        iy % 2 == 0, abs_x_pow_y,  // negative x to an even power
                        -abs_x_pow_y);             // negative x to an odd power
        e = common_subexpression_elimination(e);
        e.accept(this);
    } else if (op->call_type == Call::PureExtern && op->name == "log_f32") {
        internal_assert(op->args.size() == 1);
        Expr e = Internal::halide_log(op->args[0]);
        e.accept(this);
    } else if (op->call_type == Call::PureExtern && op->name == "exp_f32") {
        internal_assert(op->args.size() == 1);
        Expr e = Internal::halide_exp(op->args[0]);
        e.accept(this);
    } else if (op->call_type == Call::PureExtern &&
               (op->name == "is_nan_f32" || op->name == "is_nan_f64" || op->name == "is_nan_f16")) {
        internal_assert(op->args.size() == 1);
        Value *a = codegen(op->args[0]);

        /* NaNs are not supposed to exist in "no NaNs" compilation
         * mode, but it appears llvm special cases the unordered
         * compare instruction when the global NoNaNsFPMath option is
         * set and still checks for a NaN. However if the nnan flag is
         * set on the instruction itself, llvm treats the comparison
         * as always false. Thus we always turn off the per-instruction
         * fast-math flags for this instruction. I.e. it is always
         * treated as strict. Note that compilation may still be in
         * fast-math mode due to global options, but that's ok due to
         * the aforementioned special casing. */
        value = builder->CreateFCmpUNO(a, a);
    } else if (op->call_type == Call::PureExtern &&
               (op->name == "is_inf_f32" || op->name == "is_inf_f64" || op->name == "is_inf_f16")) {
        internal_assert(op->args.size() == 1);

        // isinf(e) -> (fabs(e) == infinity)
        Expr e = op->args[0];
        internal_assert(e.type().is_float());
        Expr inf = e.type().max();
        std::string name = unique_name('t');
        Expr var = Variable::make(e.type(), name);
        sym_push(name, codegen(e));
        {
            ScopedValue<bool> old_in_strict_float(in_strict_float, true);
            codegen(abs(var) == inf);
        }
        sym_pop(name);
    } else if (op->call_type == Call::PureExtern &&
               (op->name == "is_finite_f32" || op->name == "is_finite_f64" || op->name == "is_finite_f16")) {
        internal_assert(op->args.size() == 1);
        internal_assert(op->args[0].type().is_float());

        // isfinite(e) -> (fabs(e) != infinity && !isnan(e)) -> (fabs(e) != infinity && e == e)
        Expr e = op->args[0];
        Expr inf = e.type().max();
        internal_assert(e.type().is_float());
        std::string name = unique_name('t');
        Expr var = Variable::make(e.type(), name);
        sym_push(name, codegen(e));
        {
            ScopedValue<bool> old_in_strict_float(in_strict_float, true);
            codegen(abs(var) != inf && var == var);
        }
        sym_pop(name);
    } else {
        // It's an extern call.

        std::string name;
        if (op->call_type == Call::ExternCPlusPlus) {
            user_assert(get_target().has_feature(Target::CPlusPlusMangling)) << "Target must specify C++ name mangling (\"c_plus_plus_name_mangling\") in order to call C++ externs. (" << op->name << ")\n";

            std::vector<std::string> namespaces;
            name = extract_namespaces(op->name, namespaces);
            std::vector<ExternFuncArgument> mangle_args;
            mangle_args.reserve(op->args.size());
            for (const auto &arg : op->args) {
                mangle_args.emplace_back(arg);
            }
            name = cplusplus_function_mangled_name(name, namespaces, op->type, mangle_args, get_target());
        } else {
            name = op->name;
        }

        // Codegen the args
        vector<Value *> args(op->args.size());
        for (size_t i = 0; i < op->args.size(); i++) {
            args[i] = codegen(op->args[i]);
        }

        llvm::Function *fn = module->getFunction(name);

        llvm::Type *result_type = llvm_type_of(upgrade_type_for_argument_passing(op->type));

        // Add a user context arg as needed. It's never a vector.
        bool takes_user_context = function_takes_user_context(op->name);
        if (takes_user_context) {
            internal_assert(fn) << "External function " << op->name << " is marked as taking user_context, but is not in the runtime module. Check if runtime_api.cpp needs to be rebuilt.\n";
            debug(4) << "Adding user_context to " << op->name << " args\n";
            args.insert(args.begin(), get_user_context());
        }

        // If we can't find it, declare it extern "C"
        if (!fn) {
            vector<llvm::Type *> arg_types(args.size());
            for (size_t i = 0; i < args.size(); i++) {
                arg_types[i] = args[i]->getType();
                if (arg_types[i]->isVectorTy()) {
                    VectorType *vt = dyn_cast<VectorType>(arg_types[i]);
                    arg_types[i] = vt->getElementType();
                }
            }

            llvm::Type *scalar_result_type = result_type;
            if (result_type->isVectorTy()) {
                VectorType *vt = dyn_cast<VectorType>(result_type);
                scalar_result_type = vt->getElementType();
            }

            FunctionType *func_t = FunctionType::get(scalar_result_type, arg_types, false);

            fn = llvm::Function::Create(func_t, llvm::Function::ExternalLinkage, name, module.get());
            fn->setCallingConv(CallingConv::C);
            debug(4) << "Did not find " << op->name << ". Declared it extern \"C\".\n";
        } else {
            debug(4) << "Found " << op->name << "\n";

            // TODO: Say something more accurate here as there is now
            // partial information in the handle_type field, but it is
            // not clear it can be matched to the LLVM types and it is
            // not always there.
            // Halide's type system doesn't preserve pointer types
            // correctly (they just get called "Handle()"), so we may
            // need to pointer cast to the appropriate type. Only look at
            // fixed params (not varags) in llvm function.
            FunctionType *func_t = fn->getFunctionType();
            for (size_t i = takes_user_context ? 1 : 0;
                 i < std::min(args.size(), (size_t)(func_t->getNumParams()));
                 i++) {
                Expr halide_arg = takes_user_context ? op->args[i - 1] : op->args[i];
                if (halide_arg.type().is_handle()) {
                    llvm::Type *t = func_t->getParamType(i);

                    // Widen to vector-width as needed. If the
                    // function doesn't actually take a vector,
                    // individual lanes will be extracted below.
                    if (halide_arg.type().is_vector() &&
                        !t->isVectorTy()) {
                        t = get_vector_type(t, halide_arg.type().lanes());
                    }

                } else if (args[i]->getType()->isVectorTy()) {
                    llvm::Type *t = func_t->getParamType(i);
                    if (t->isVectorTy()) {
                        args[i] = match_vector_type_scalable(args[i], t);
                    }
                }
            }
        }

        if (op->type.is_scalar()) {
            CallInst *call = builder->CreateCall(fn, args);
            if (op->is_pure()) {
                call->setDoesNotAccessMemory();
            }
            value = call;
        } else {

            // Check if a vector version of the function already
            // exists at some useful width.
            pair<llvm::Function *, int> vec =
                find_vector_runtime_function(name, op->type.lanes());
            llvm::Function *vec_fn = vec.first;
            int w = vec.second;

            if (vec_fn) {
                value = call_intrin(llvm_type_of(op->type), w,
                                    get_llvm_function_name(vec_fn), args);
            } else {

                // No vector version found. Scalarize. Extract each simd
                // lane in turn and do one scalar call to the function.
                value = PoisonValue::get(result_type);
                for (int i = 0; i < op->type.lanes(); i++) {
                    Value *idx = ConstantInt::get(i32_t, i);
                    vector<Value *> arg_lane(args.size());
                    for (size_t j = 0; j < args.size(); j++) {
                        if (args[j]->getType()->isVectorTy()) {
                            arg_lane[j] = builder->CreateExtractElement(args[j], idx);
                        } else {
                            arg_lane[j] = args[j];
                        }
                    }
                    CallInst *call = builder->CreateCall(fn, arg_lane);
                    if (op->is_pure()) {
                        call->setDoesNotAccessMemory();
                    }
                    if (!call->getType()->isVoidTy()) {
                        value = builder->CreateInsertElement(value, call, idx);
                    }  // otherwise leave it as undef.
                }
            }
        }
    }
}

void CodeGen_LLVM::visit(const Prefetch *op) {
    internal_error << "Prefetch encountered during codegen\n";
}

void CodeGen_LLVM::visit(const Let *op) {
    Value *v = codegen(op->value);
    sym_push(op->name, v);
    add_debug_variable(op->name, op->value.type(), v);
    value = codegen(op->body);
    sym_pop(op->name);
}

void CodeGen_LLVM::visit(const LetStmt *op) {
    Value *v = codegen(op->value);
    sym_push(op->name, v);
    add_debug_variable(op->name, op->value.type(), v);
    codegen(op->body);
    sym_pop(op->name);
}

void CodeGen_LLVM::visit(const AssertStmt *op) {
    create_assertion(codegen(op->condition), op->message);
}

Constant *CodeGen_LLVM::create_string_constant(const string &s) {
    map<string, Constant *>::iterator iter = string_constants.find(s);
    if (iter == string_constants.end()) {
        vector<char> data;
        data.reserve(s.size() + 1);
        data.insert(data.end(), s.begin(), s.end());
        data.push_back(0);
        Constant *val = create_binary_blob(data, "str");
        string_constants[s] = val;
        return val;
    } else {
        return iter->second;
    }
}

Constant *CodeGen_LLVM::create_binary_blob(const vector<char> &data, const string &name, bool constant) {
    internal_assert(!data.empty());
    llvm::Type *type = ArrayType::get(i8_t, data.size());
    GlobalVariable *global = new GlobalVariable(*module, type,
                                                constant, GlobalValue::PrivateLinkage,
                                                nullptr, name);
    ArrayRef<unsigned char> data_array((const unsigned char *)&data[0], data.size());
    global->setInitializer(ConstantDataArray::get(*context, data_array));
    size_t alignment = 32;
    size_t native_vector_bytes = (size_t)(native_vector_bits() / 8);
    if (data.size() > alignment && native_vector_bytes > alignment) {
        alignment = native_vector_bytes;
    }
    global->setAlignment(llvm::Align(alignment));

    return global;
}

void CodeGen_LLVM::place_lookup_tables(const Module &input) {
    // Lay out the lookup tables in one page-aligned region, such that each
    // table either keeps the margin from a page boundary or crosses it. This
    // holds even for boundaries next to other tables in the region, as those
    // may belong to pipelines that never run. Within a page, tables can be
    // packed tightly, and whatever follows the region in the page of its last
    // table is harmless. The region goes in its own section, because Mach-O
    // linkers keep every atom of a section at its address modulo the
    // section's alignment, so a page-aligned atom in __TEXT,__const would
    // also scatter the module's other constants.
    placed_lookup_tables.clear();
    if (!places_lookup_tables(target) || input.buffers().empty()) {
        return;
    }
    std::set<std::string> loaded_buffers;
    for (const auto &f : input.functions()) {
        visit_with(f.body, [&](auto *self, const Load *op) {
            if (op->image.defined()) {
                loaded_buffers.insert(op->image.name());
            }
            self->visit_base(op);
        });
    }
    vector<const Buffer<> *> tables;
    for (const auto &b : input.buffers()) {
        if (b.dimensions() != 0 && b.size_in_bytes() > lookup_table_min_size && loaded_buffers.count(b.name())) {
            tables.push_back(&b);
        }
    }
    if (tables.empty()) {
        return;
    }

    const size_t page = lookup_table_page_size, margin = lookup_table_margin;
    const size_t align = std::max<size_t>(32, native_vector_bits() / 8);
    auto round_up = [](size_t x, size_t m) { return (x + m - 1) / m * m; };

    // First-fit, largest first.
    std::stable_sort(tables.begin(), tables.end(),
                     [](const Buffer<> *a, const Buffer<> *b) { return a->size_in_bytes() > b->size_in_bytes(); });
    vector<std::pair<size_t, size_t>> extents;
    size_t region_size = 0;
    for (const Buffer<> *b : tables) {
        const size_t size = b->size_in_bytes();
        vector<size_t> candidates;
        for (size_t p = 0; p <= round_up(region_size, page); p += page) {
            candidates.push_back(p + margin);
            // Far enough into the page to end just past the end of a later page.
            candidates.push_back(p + std::max(margin, round_up(page - size % page + 1, align)));
        }
        for (const auto &e : extents) {
            candidates.push_back(round_up(e.second, align));
        }
        std::sort(candidates.begin(), candidates.end());
        const size_t begin = *std::find_if(candidates.begin(), candidates.end(), [&](size_t b) {
            const size_t e = b + size;
            return b % page >= margin && (e - 1) % page < page - margin &&
                   std::none_of(extents.begin(), extents.end(), [&](const auto &x) { return b < x.second && x.first < e; });
        });
        extents.emplace_back(begin, begin + size);
        region_size = std::max(region_size, begin + size);
    }

    vector<size_t> order(extents.size());
    std::iota(order.begin(), order.end(), 0);
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return extents[a] < extents[b]; });
    vector<llvm::Type *> types;
    vector<Constant *> inits;
    size_t pos = 0;
    for (size_t i : order) {
        if (extents[i].first > pos) {
            types.push_back(ArrayType::get(i8_t, extents[i].first - pos));
            inits.push_back(ConstantAggregateZero::get(types.back()));
        }
        const size_t size = tables[i]->size_in_bytes();
        ArrayRef<unsigned char> data_array((const unsigned char *)tables[i]->data(), size);
        types.push_back(ArrayType::get(i8_t, size));
        inits.push_back(ConstantDataArray::get(*context, data_array));
        pos = extents[i].second;
    }

    StructType *type = StructType::get(*context, types, /* isPacked */ true);
    auto *region = new GlobalVariable(*module, type, true, GlobalValue::PrivateLinkage,
                                      ConstantStruct::get(type, inits), "halide_lookup_tables");
    region->setAlignment(llvm::Align(page));
    region->setSection("__TEXT,__halide_const");
    llvm::IntegerType *offset_ty = module->getDataLayout().getIndexType(*context, region->getAddressSpace());
    for (size_t i = 0; i < extents.size(); i++) {
        Constant *offset = ConstantInt::get(offset_ty, extents[i].first);
#if LLVM_VERSION >= 240
        placed_lookup_tables[tables[i]->name()] =
            ConstantExpr::getPtrAdd(region, offset, GEPNoWrapFlags::inBounds());
#else
        placed_lookup_tables[tables[i]->name()] =
            ConstantExpr::getInBoundsGetElementPtr(i8_t, region, offset);
#endif
    }
}

void CodeGen_LLVM::create_assertion(Value *cond, const Expr &message, llvm::Value *error_code) {

    internal_assert(!message.defined() || message.type() == Int(32))
        << "Assertion result is not an int: " << message;

    if (target.has_feature(Target::NoAsserts)) {
        return;
    }

    // If the condition is a vector, fold it down to a scalar
    VectorType *vt = dyn_cast<VectorType>(cond->getType());
    if (vt) {
        Value *scalar_cond = builder->CreateExtractElement(cond, ConstantInt::get(i32_t, 0));
        for (int i = 1; i < get_vector_num_elements(vt); i++) {
            Value *lane = builder->CreateExtractElement(cond, ConstantInt::get(i32_t, i));
            scalar_cond = builder->CreateAnd(scalar_cond, lane);
        }
        cond = scalar_cond;
    }

    // Make a new basic block for the assert
    BasicBlock *assert_fails_bb = BasicBlock::Create(*context, "assert failed", function);
    BasicBlock *assert_succeeds_bb = BasicBlock::Create(*context, "assert succeeded", function);

    // If the condition fails, enter the assert body, otherwise, enter the block after
    builder->CreateCondBr(cond, assert_succeeds_bb, assert_fails_bb, very_likely_branch);

    // Build the failure case
    builder->SetInsertPoint(assert_fails_bb);

    // Call the error handler
    if (!error_code) {
        error_code = codegen(message);
    }

    return_with_error_code(error_code);

    // Continue on using the success case
    builder->SetInsertPoint(assert_succeeds_bb);
}

void CodeGen_LLVM::return_with_error_code(llvm::Value *error_code) {
    // Branch to the destructor block, which cleans up and then bails out.
    BasicBlock *dtors = get_destructor_block();

    // Hook up our error code to the phi node that the destructor block starts with.
    PHINode *phi = dyn_cast<PHINode>(dtors->begin());
    internal_assert(phi) << "The destructor block is supposed to start with a phi node\n";
    phi->addIncoming(error_code, builder->GetInsertBlock());

    builder->CreateBr(get_destructor_block());
}

void CodeGen_LLVM::visit(const ProducerConsumer *op) {
    producer_consumer_id++;

    string name;
    if (op->is_producer) {
        name = std::to_string(producer_consumer_id) + std::string("_produce_") + op->name;
    } else {
        name = std::to_string(producer_consumer_id) + std::string("_consume_") + op->name;
    }
    BasicBlock *produce = BasicBlock::Create(*context, name, function);
    builder->CreateBr(produce);
    builder->SetInsertPoint(produce);
    codegen(op->body);
}

void CodeGen_LLVM::visit(const For *op) {
    Value *min = codegen(op->min);
    Value *max = codegen(op->max);
    const Acquire *acquire = op->body.as<Acquire>();

    // TODO(zvookin): remove this after validating it doesn't happen
    internal_assert(!(op->for_type == ForType::Parallel ||
                      (op->for_type == ForType::Serial &&
                       acquire &&
                       !expr_uses_var(acquire->count, op->name))));

    if (op->for_type == ForType::Serial) {

        BasicBlock *preheader_bb = builder->GetInsertBlock();

        // Make a new basic block for the loop
        for_loop_id++;
        BasicBlock *loop_bb = BasicBlock::Create(
            *context, std::to_string(for_loop_id) + std::string("_for_") + op->name, function);
        // Create the block that comes after the loop
        BasicBlock *after_bb = BasicBlock::Create(
            *context, std::to_string(for_loop_id) + std::string("_end_for_") + op->name, function);

        // If min <= max, fall through to the loop bb
        Value *enter_condition = builder->CreateICmpSLE(min, max);
        builder->CreateCondBr(enter_condition, loop_bb, after_bb, very_likely_branch);
        builder->SetInsertPoint(loop_bb);

        // Make our phi node.
        PHINode *phi = builder->CreatePHI(i32_t, 2);
        phi->addIncoming(min, preheader_bb);

        // Within the loop, the variable is equal to the phi value
        sym_push(op->name, phi);

        // The loop variable only exists in the debugger within the loop,
        // which includes the code that steps it, like a C for loop.
        DIScope *outer_scope = debug_info ? debug_info->scope : nullptr;
        if (outer_scope) {
            DebugInfo &d = *debug_info;
            const unsigned line = d.location->getLine(), column = d.location->getColumn();
            d.scope = d.builder->createLexicalBlock(outer_scope, d.file, line, column);
            d.location = DILocation::get(*context, line, column, d.scope);
            builder->SetCurrentDebugLocation(d.location);
        }
        add_debug_variable(op->name, Int(32), phi);

        // Emit the loop body
        codegen(op->body);

        // Update the counter
        Value *next_var = builder->CreateNSWAdd(phi, ConstantInt::get(i32_t, 1));

        // Add the back-edge to the phi node
        phi->addIncoming(next_var, builder->GetInsertBlock());

        // Maybe exit the loop
        Value *end_condition = builder->CreateICmpSLE(next_var, max);
        builder->CreateCondBr(end_condition, loop_bb, after_bb);

        builder->SetInsertPoint(after_bb);

        // Pop the loop variable from the scope
        sym_pop(op->name);
        if (outer_scope) {
            debug_info->scope = outer_scope;
        }
    } else {
        internal_error << "Unknown type of For node. Only Serial and Parallel For nodes should survive down to codegen.\n";
    }
}

void CodeGen_LLVM::visit(const Store *op) {
    if (!emit_atomic_stores) {
        // Peel lets off the index to make us more likely to pattern
        // match a ramp.
        if (const Let *let = op->index.as<Let>()) {
            Stmt s = op->with(op->value, let->body, op->predicate, op->alignment);
            codegen(LetStmt::make(let->name, let->value, s));
            return;
        }
    }

    // Fix up the type
    Halide::Type value_type = op->value.type();
    Halide::Type storage_type = upgrade_type_for_storage(value_type);
    if (value_type != storage_type) {
        Expr v = value_type.is_bool() ? cast(storage_type, op->value) : reinterpret(storage_type, op->value);
        codegen(op->with(v, op->index, op->predicate, op->alignment));
        return;
    }

    if (inside_atomic_mutex_node) {
        user_assert(value_type.is_scalar())
            << "The vectorized atomic operation for the store " << op->name
            << " is lowered into a mutex lock, which does not support vectorization.\n";
    }

    bool recursive = (expr_uses_var(op->index, op->name) ||
                      expr_uses_var(op->value, op->name));
    // Issue atomic store if we are inside an atomic node.
    if (emit_atomic_stores && recursive) {
        codegen_atomic_rmw(op);
        return;
    }

    // Predicated store.
    if (!is_const_one(op->predicate)) {
        codegen_predicated_store(op);
        return;
    }

    auto annotate_store = [&](StoreInst *store, const Expr &index) {
        add_tbaa_metadata(store, op->name, index);
        if (op->is_streaming && !emit_atomic_stores) {
            add_streaming_metadata(store);
        }
        if (emit_atomic_stores) {
            store->setAtomic(AtomicOrdering::Monotonic);
        }
    };

    Value *val = codegen(op->value);

    if (value_type.is_scalar()) {
        // Scalar
        Value *ptr = codegen_buffer_pointer(op->name, value_type, op->index);
        StoreInst *store = builder->CreateAlignedStore(val, ptr, llvm::Align(value_type.bytes()));
        annotate_store(store, op->index);
    } else if (const Let *let = op->index.as<Let>()) {
        Stmt s = op->with(op->value, let->body, op->predicate, op->alignment);
        codegen(LetStmt::make(let->name, let->value, s));
    } else {
        int alignment = value_type.bytes();
        const Ramp *ramp = op->index.as<Ramp>();
        // TODO(zvookin): consider splitting out vector predication path. Current
        // code shows how vector predication would simplify things as the
        // following scalarization cases would go away.
        bool is_dense = ramp && is_const_one(ramp->stride);
        if (use_llvm_vp_intrinsics || is_dense) {

            int native_bits = native_vector_bits();
            int native_bytes = native_bits / 8;

            // Boost the alignment if possible, up to the native vector width.
            ModulusRemainder mod_rem = op->alignment;
            while ((mod_rem.remainder & 1) == 0 &&
                   (mod_rem.modulus & 1) == 0 &&
                   alignment < native_bytes) {
                mod_rem.modulus /= 2;
                mod_rem.remainder /= 2;
                alignment *= 2;
            }

            // If it is an external buffer, then we cannot assume that its pointer
            // is aligned to at least the native vector width. However, we may be able to do
            // better than just assuming that it is unaligned.
            if (op->param.defined()) {
                alignment = gcd(alignment, external_buffer_alignment(op->param));
            }

            // For dense vector stores wider than the native vector
            // width, bust them up into native vectors.
            int store_lanes = value_type.lanes();
            int native_lanes = maximum_vector_bits() / value_type.bits();
            if (op->is_streaming) {
                native_lanes = std::max(native_lanes, minimum_streaming_vector_bits / value_type.bits());
            }

            Expr base = ramp ? ramp->base : 0;
            Expr stride = ramp ? ramp->stride : 0;
            Value *stride_val = (!is_dense && ramp) ? codegen(stride) : nullptr;
            Value *index = !ramp ? codegen(op->index) : nullptr;

            for (int i = 0; i < store_lanes; i += native_lanes) {
                int slice_lanes = std::min(native_lanes, store_lanes - i);
                Expr slice_base = simplify(base + i * stride);
                Expr slice_stride = make_one(slice_base.type());
                Expr slice_index = slice_lanes == 1 ? slice_base : Ramp::make(slice_base, slice_stride, slice_lanes);
                Value *slice_val = slice_vector(val, i, slice_lanes);
                Value *vec_ptr = codegen_buffer_pointer(op->name, value_type.element_of(), slice_base);
                if (is_dense || slice_lanes == 1) {
                    if (try_vector_predication_intrinsic("llvm.vp.store", void_t, slice_lanes, AllEnabledMask(),
                                                         {VPArg(slice_val, 0), VPArg(vec_ptr, 1, alignment)})) {
                        add_tbaa_metadata(dyn_cast<Instruction>(value), op->name, slice_index);
                    } else {
                        StoreInst *store = builder->CreateAlignedStore(slice_val, vec_ptr, llvm::Align(alignment));
                        annotate_store(store, slice_index);
                    }
                } else if (ramp) {
                    if (get_target().bits == 64 && !stride_val->getType()->isIntegerTy(64)) {
                        stride_val = builder->CreateIntCast(stride_val, i64_t, true);
                    }
                    bool generated = try_vector_predication_intrinsic("llvm.experimental.vp.strided.store", void_t, slice_lanes, AllEnabledMask(),
                                                                      {VPArg(slice_val, 0), VPArg(vec_ptr, 1, alignment), VPArg(stride_val, 2)});
                    internal_assert(generated) << "Using vector predicated intrinsics, but code generation was not successful for strided store.\n";
                    add_tbaa_metadata(dyn_cast<Instruction>(value), op->name, slice_index);
                } else {
                    Value *slice_index = slice_vector(index, i, slice_lanes);
                    Value *vec_ptrs = codegen_buffer_pointer(op->name, value_type, slice_index);
                    bool generated = try_vector_predication_intrinsic("llvm.vp.scatter", void_t, slice_lanes, AllEnabledMask(),
                                                                      {VPArg(slice_val, 0), VPArg(vec_ptrs, 1, alignment)});
                    internal_assert(generated) << "Using vector predicated intrinsics, but code generation was not successful for gathering store.\n";
                }
            }
        } else if (ramp) {
            Type ptr_type = value_type.element_of();
            Value *ptr = codegen_buffer_pointer(op->name, ptr_type, ramp->base);
            const IntImm *const_stride = ramp->stride.as<IntImm>();
            Value *stride = codegen(ramp->stride);
            llvm::Type *load_type = llvm_type_of(ptr_type);
            // Scatter without generating the indices as a vector
            for (int i = 0; i < ramp->lanes; i++) {
                Constant *lane = ConstantInt::get(i32_t, i);
                Value *v = builder->CreateExtractElement(val, lane);
                if (const_stride) {
                    // Use a constant offset from the base pointer
                    Value *p =
                        builder->CreateConstInBoundsGEP1_32(
                            load_type, ptr,
                            const_stride->value * i);
                    StoreInst *store = builder->CreateStore(v, p);
                    annotate_store(store, op->index);
                } else {
                    // Increment the pointer by the stride for each element
                    StoreInst *store = builder->CreateStore(v, ptr);
                    annotate_store(store, op->index);
                    ptr = CreateInBoundsGEP(builder.get(), load_type, ptr, stride);
                }
            }
        } else {
            // Scatter
            Value *index = codegen(op->index);
            for (int i = 0; i < value_type.lanes(); i++) {
                Value *lane = ConstantInt::get(i32_t, i);
                Value *idx = builder->CreateExtractElement(index, lane);
                Value *v = builder->CreateExtractElement(val, lane);
                Value *ptr = codegen_buffer_pointer(op->name, value_type.element_of(), idx);
                StoreInst *store = builder->CreateStore(v, ptr);
                annotate_store(store, op->index);
            }
        }
    }
}

void CodeGen_LLVM::codegen_asserts(const vector<const AssertStmt *> &asserts) {
    if (target.has_feature(Target::NoAsserts)) {
        return;
    }

    if (asserts.size() < 4) {
        for (const auto *a : asserts) {
            codegen(Stmt(a));
        }
        return;
    }

    internal_assert(asserts.size() <= 63);

    // Mix all the conditions together into a bitmask

    Expr bitmask = make_const(UInt(64), ((uint64_t)1) << 63);
    for (size_t i = 0; i < asserts.size(); i++) {
        bitmask = bitmask | (cast<uint64_t>(!asserts[i]->condition) << i);
    }

    Expr switch_case = count_trailing_zeros(bitmask);

    BasicBlock *no_errors_bb = BasicBlock::Create(*context, "no_errors_bb", function);

    // Now switch on the bitmask to the correct failure
    Expr case_idx = cast<int32_t>(count_trailing_zeros(bitmask));
    llvm::SmallVector<uint32_t, 64> weights;
    weights.push_back(1 << 30);
    for (int i = 0; i < (int)asserts.size(); i++) {
        weights.push_back(0);
    }
    llvm::MDBuilder md_builder(*context);
    llvm::MDNode *switch_very_likely_branch = md_builder.createBranchWeights(weights);
    auto *switch_inst = builder->CreateSwitch(codegen(case_idx), no_errors_bb, asserts.size(), switch_very_likely_branch);
    for (int i = 0; i < (int)asserts.size(); i++) {
        BasicBlock *fail_bb = BasicBlock::Create(*context, "assert_failed", function);
        switch_inst->addCase(ConstantInt::get(IntegerType::get(*context, 32), i), fail_bb);
        builder->SetInsertPoint(fail_bb);
        Value *v = codegen(asserts[i]->message);
        builder->CreateRet(v);
    }
    builder->SetInsertPoint(no_errors_bb);
}

void CodeGen_LLVM::visit(const Block *op) {
    // Peel blocks of assertions with pure conditions
    const AssertStmt *a = op->first.as<AssertStmt>();
    if (a && is_pure(a->condition)) {
        vector<const AssertStmt *> asserts;
        asserts.push_back(a);
        Stmt s = op->rest;
        while ((op = s.as<Block>()) && (a = op->first.as<AssertStmt>()) && is_pure(a->condition) && asserts.size() < 63) {
            asserts.push_back(a);
            s = op->rest;
        }
        codegen_asserts(asserts);
        codegen(s);
    } else {
        codegen(op->first);
        codegen(op->rest);
    }
}

void CodeGen_LLVM::visit(const Realize *op) {
    internal_error << "Realize encountered during codegen\n";
}

void CodeGen_LLVM::visit(const Provide *op) {
    internal_error << "Provide encountered during codegen\n";
}

void CodeGen_LLVM::visit(const IfThenElse *op) {

    // Gather the conditions and values in an if-else chain
    vector<pair<Expr, Stmt>> blocks;
    Stmt final_else;
    const IfThenElse *next_if = op;
    do {
        blocks.emplace_back(next_if->condition,
                            next_if->then_case);
        final_else = next_if->else_case;
        next_if = final_else.defined() ? final_else.as<IfThenElse>() : nullptr;
    } while (next_if);

    // Check if we should use a switch statement or an if-else tree
    Expr lhs;
    bool use_switch = blocks.size() > 1;
    vector<int> rhs;
    for (auto &block : blocks) {
        const EQ *eq = block.first.as<EQ>();
        auto r = eq ? as_const_int(eq->b) : std::nullopt;
        if (eq &&
            r &&
            Int(32).can_represent(*r) &&
            is_pure(eq->a) &&
            is_const(eq->b) &&
            (!lhs.defined() || equal(lhs, eq->a))) {
            lhs = eq->a;
            rhs.push_back((int)*r);
        } else {
            use_switch = false;
        }
    }

    if (use_switch) {
        // Conditions are all of the form expr == constant for a
        // consistent expr and different constants. Use a switch
        // statement.

        BasicBlock *after_bb = BasicBlock::Create(*context, "after_bb", function);
        BasicBlock *default_bb = BasicBlock::Create(*context, "default_bb", function);

        auto *switch_inst = builder->CreateSwitch(codegen(lhs), default_bb, blocks.size());
        for (int i = 0; i < (int)blocks.size(); i++) {
            string name = "case_" + std::to_string(rhs[i]) + "_bb";
            BasicBlock *case_bb = BasicBlock::Create(*context, name, function);
            switch_inst->addCase(ConstantInt::get(IntegerType::get(*context, 32), rhs[i], /*isSigned=*/true), case_bb);
            builder->SetInsertPoint(case_bb);
            codegen(blocks[i].second);
            builder->CreateBr(after_bb);
        }

        builder->SetInsertPoint(default_bb);
        if (final_else.defined()) {
            codegen(final_else);
        }
        builder->CreateBr(after_bb);

        builder->SetInsertPoint(after_bb);
    } else {
        // Codegen an regular if-else chain using branches.

        BasicBlock *after_bb = BasicBlock::Create(*context, "after_bb", function);

        for (const auto &p : blocks) {
            BasicBlock *then_bb = BasicBlock::Create(*context, "then_bb", function);
            BasicBlock *next_bb = BasicBlock::Create(*context, "next_bb", function);
            builder->CreateCondBr(codegen(p.first), then_bb, next_bb);
            builder->SetInsertPoint(then_bb);
            codegen(p.second);
            builder->CreateBr(after_bb);
            builder->SetInsertPoint(next_bb);
        }

        if (final_else.defined()) {
            codegen(final_else);
        }
        builder->CreateBr(after_bb);

        builder->SetInsertPoint(after_bb);
    }
}

void CodeGen_LLVM::visit(const Evaluate *op) {
    codegen(op->value);

    // Discard result
    value = nullptr;
}

void CodeGen_LLVM::visit(const Shuffle *op) {
    vector<Value *> vecs;
    vecs.reserve(op->vectors.size());
    for (const Expr &e : op->vectors) {
        vecs.push_back(codegen(e));
    }

    // Handle simple broadcasts, which can be generated by the recursive calls below.
    if (op->vectors.size() == 1) {
        bool all_indices_the_same = true;
        internal_assert(!op->indices.empty());
        for (int i : op->indices) {
            all_indices_the_same &= (i == op->indices[0]);
        }
        if (all_indices_the_same) {
            value = vecs[0];
            if (value->getType()->isVectorTy()) {
                value = builder->CreateExtractElement(value, ConstantInt::get(i32_t, op->indices[0]));
            } else {
                internal_assert(op->indices[0] == 0);
            }
            if (op->indices.size() > 1) {
                value = create_broadcast(value, op->indices.size());
            }
            return;
        }
    }

    if (op->is_interleave()) {
        value = interleave_vectors(vecs);
    } else if (op->is_repeat_each_lane()) {
        // A single shufflevector is the simplest thing, and LLVM backends
        // generally lower it well (better than an interleave tree).
        value = shuffle_vectors(vecs[0], op->indices);
    } else if (auto transpose_cols = op->is_transpose()) {
        int cols = *transpose_cols;
        int rows = op->vectors[0].type().lanes() / cols;
        if (is_power_of_two(cols) &&
            !is_power_of_two(rows)) {
            // We're doing something like vectorizing over c and x when storing
            // packed rgb. Best handled as an interleave.
            std::vector<Value *> slices(rows);
            for (int i = 0; i < rows; i++) {
                slices[i] = slice_vector(vecs[0], i * cols, cols);
            }
            value = interleave_vectors(slices);
        } else {
            // Deinterleave out the cols of the input matrix and concat
            // them. Occurs when, for example, loading packed RGB and
            // vectorizing across x.
            value = concat_vectors(deinterleave_vector(vecs[0], cols));
        }
    } else if (op->is_concat()) {
        value = concat_vectors(vecs);
    } else {
        auto can_divide_lanes = [this](int lanes, int factor) -> bool {
            if (lanes % factor) {
                return false;
            }
            if (effective_vscale == 0) {
                return true;
            } else {
                int divided = lanes / factor;
                return (divided % effective_vscale) == 0 && (divided / effective_vscale) > 1;
            }
        };

        // If the even-numbered indices equal the odd-numbered
        // indices, only generate one and then do a self-interleave.
        for (int f : {4, 3, 2}) {
            bool self_interleave = can_divide_lanes(op->indices.size(), f);
            for (size_t i = 0; i < op->indices.size(); i++) {
                self_interleave &= (op->indices[i] == op->indices[i - (i % f)]);
            }
            if (self_interleave) {
                vector<int> sub_indices;
                for (size_t i = 0; i < op->indices.size(); i += f) {
                    sub_indices.push_back(op->indices[i]);
                }
                Expr equiv = Shuffle::make(op->vectors, sub_indices);
                value = codegen(equiv);
                value = interleave_vectors(std::vector<Value *>(f, value));
                return;
            }

            // Check for an interleave of slices (i.e. an in-vector transpose)
            int step = op->type.lanes() / f;
            bool interleave_of_slices = can_divide_lanes(op->indices.size(), f) && step != 1 && op->vectors.size() == 1;
            for (int i = 0; i < step; i++) {
                for (int j = 0; j < f; j++) {
                    interleave_of_slices &= (op->indices[i * f + j] == j * step + i);
                }
            }
            if (interleave_of_slices) {
                value = codegen(op->vectors[0]);
                vector<Value *> slices;
                slices.reserve(f);
                for (int i = 0; i < f; i++) {
                    slices.push_back(slice_vector(value, i * step, step));
                }
                value = interleave_vectors(slices);
                return;
            }
        }
        // If the indices form contiguous aligned runs, do the shuffle
        // on entire sub-vectors by reinterpreting them as a wider
        // type.
        for (int f : {8, 4, 2}) {
            if (!can_divide_lanes(op->type.lanes(), f)) {
                continue;
            }

            if (op->type.bits() * f > 64) {
                continue;
            }
            bool contiguous = true;
            for (const Expr &vec : op->vectors) {
                contiguous &= can_divide_lanes(vec.type().lanes(), f);
            }
            for (size_t i = 0; i < op->indices.size(); i += f) {
                contiguous &= (op->indices[i] % f) == 0;
                for (int j = 0; j < f; j++) {
                    contiguous &= (op->indices[i + j] == op->indices[i] + j);
                }
            }
            if (contiguous) {
                vector<Expr> equiv_args;
                for (const Expr &vec : op->vectors) {
                    Type t = UInt(vec.type().bits() * f, vec.type().lanes() / f);
                    equiv_args.push_back(reinterpret(t, vec));
                }
                vector<int> equiv_indices;
                for (size_t i = 0; i < op->indices.size(); i += f) {
                    equiv_indices.push_back(op->indices[i] / f);
                }
                Expr equiv = Shuffle::make(equiv_args, equiv_indices);
                equiv = reinterpret(op->type, equiv);
                codegen(equiv);
                return;
            }
        }

        // Do a concat and then a single shuffle
        value = concat_vectors(vecs);
        if (auto slice = op->is_slice(); slice && slice->stride == 1) {
            value = slice_vector(value, op->indices[0], op->indices.size());
        } else {
            value = shuffle_vectors(value, op->indices);
        }
    }

    if (op->type.is_scalar() && value->getType()->isVectorTy()) {
        value = builder->CreateExtractElement(value, ConstantInt::get(i32_t, 0));
    }
}

void CodeGen_LLVM::visit(const VectorReduce *op) {
    codegen_vector_reduce(op, Expr());
}

void CodeGen_LLVM::codegen_vector_reduce(const VectorReduce *op, const Expr &init) {
    Expr val = op->value;
    const int output_lanes = op->type.lanes();
    const int native_lanes = maximum_vector_bits() / op->type.bits();
    const int factor = val.type().lanes() / output_lanes;
    Type elt = op->type.element_of();

    Expr (*binop)(Expr, Expr) = nullptr;
    switch (op->op) {
    case VectorReduce::Add:
        binop = Add::make;
        break;
    case VectorReduce::Mul:
        binop = Mul::make;
        break;
    case VectorReduce::Min:
        binop = Min::make;
        break;
    case VectorReduce::Max:
        binop = Max::make;
        break;
    case VectorReduce::And:
        binop = And::make;
        break;
    case VectorReduce::Or:
        binop = Or::make;
        break;
    case VectorReduce::SaturatingAdd:
        binop = Halide::saturating_add;
        break;
    }

    if (op->type.is_bool() && op->op == VectorReduce::Or) {
        // Cast to u8, use max, cast back to bool.
        Expr equiv = cast(op->value.type().with_bits(8), op->value);
        equiv = VectorReduce::make(VectorReduce::Max, equiv, op->type.lanes());
        if (init.defined()) {
            equiv = max(equiv, init);
        }
        equiv = cast(op->type, equiv);
        equiv.accept(this);
        return;
    }

    if (op->type.is_bool() && op->op == VectorReduce::And) {
        // Cast to u8, use min, cast back to bool.
        Expr equiv = cast(op->value.type().with_bits(8), op->value);
        equiv = VectorReduce::make(VectorReduce::Min, equiv, op->type.lanes());
        equiv = cast(op->type, equiv);
        if (init.defined()) {
            equiv = min(equiv, init);
        }
        equiv.accept(this);
        return;
    }

    if (elt == Float(16) && upgrade_type_for_arithmetic(elt) != elt) {
        Expr equiv = cast(op->value.type().with_bits(32), op->value);
        equiv = VectorReduce::make(op->op, equiv, op->type.lanes());
        if (init.defined()) {
            equiv = binop(equiv, init);
        }
        equiv = cast(op->type, equiv);
        equiv.accept(this);
        return;
    }

    if (output_lanes == 1) {
        const int input_lanes = val.type().lanes();
        const int input_bytes = input_lanes * val.type().bytes();
        const int vscale = std::max(effective_vscale, 1);
        const bool llvm_has_intrinsic =
            // Must be one of these ops
            ((op->op == VectorReduce::Add ||
              op->op == VectorReduce::Mul ||
              op->op == VectorReduce::Min ||
              op->op == VectorReduce::Max) &&
             (use_llvm_vp_intrinsics ||
              // Must be a power of two lanes
              ((input_lanes >= 2 * vscale) &&
               ((input_lanes & (input_lanes - 1)) == 0) &&
               // int versions exist up to 1024 bits
               ((!op->type.is_float() && input_bytes <= 1024) ||
                // float versions exist up to 16 lanes
                input_lanes <= 16 * vscale))));

        if (llvm_has_intrinsic) {
            const char *name = "<err>";
            bool takes_initial_value = use_llvm_vp_intrinsics;
            Expr initial_value = init;
            if (op->type.is_float()) {
                switch (op->op) {
                case VectorReduce::Add:
                    name = "fadd";
                    takes_initial_value = true;
                    if (!initial_value.defined()) {
                        initial_value = make_zero(op->type);
                    }
                    break;
                case VectorReduce::Mul:
                    name = "fmul";
                    takes_initial_value = true;
                    if (!initial_value.defined()) {
                        initial_value = make_one(op->type);
                    }
                    break;
                case VectorReduce::Min:
                    name = "fmin";
                    // TODO(zvookin): Not correct for strict_float. See: https://github.com/halide/Halide/issues/7118
                    if (takes_initial_value && !initial_value.defined()) {
                        initial_value = op->type.max();
                    }
                    break;
                case VectorReduce::Max:
                    name = "fmax";
                    // TODO(zvookin): Not correct for strict_float. See: https://github.com/halide/Halide/issues/7118
                    if (takes_initial_value && !initial_value.defined()) {
                        initial_value = op->type.min();
                    }
                    break;
                default:
                    break;
                }
            } else if (op->type.is_int() || op->type.is_uint()) {
                switch (op->op) {
                case VectorReduce::Add:
                    name = "add";
                    if (takes_initial_value && !initial_value.defined()) {
                        initial_value = make_zero(op->type);
                    }
                    break;
                case VectorReduce::Mul:
                    name = "mul";
                    if (takes_initial_value && !initial_value.defined()) {
                        initial_value = make_one(op->type);
                    }
                    break;
                case VectorReduce::Min:
                    name = op->type.is_int() ? "smin" : "umin";
                    if (takes_initial_value && !initial_value.defined()) {
                        initial_value = op->type.max();
                    }
                    break;
                case VectorReduce::Max:
                    name = op->type.is_int() ? "smax" : "umax";
                    if (takes_initial_value && !initial_value.defined()) {
                        initial_value = op->type.min();
                    }
                    break;
                default:
                    break;
                }
            }

            if (use_llvm_vp_intrinsics) {
                string vp_name = "llvm.vp.reduce." + std::string(name);
                codegen(initial_value);
                llvm::Value *init = value;
                codegen(op->value);
                llvm::Value *val = value;
                bool generated = try_vector_predication_intrinsic(vp_name, llvm_type_of(op->type), op->value.type().lanes(),
                                                                  AllEnabledMask(), {VPArg(init), VPArg(val, 0)});
                internal_assert(generated) << "Vector predication intrinsic generation failed for vector reduction " << name << "\n";
            } else {
                std::stringstream build_name;
                build_name << "llvm.vector.reduce.";
                build_name << name;
                build_name << mangle_llvm_type(get_vector_type(llvm_type_of(elt), val.type().lanes()));

                string intrin_name = build_name.str();

                vector<Expr> args;
                if (takes_initial_value) {
                    args.push_back(initial_value);
                    initial_value = Expr();
                }
                args.push_back(op->value);

                // Make sure the declaration exists, or the codegen for
                // call will assume that the args should scalarize.
                if (!module->getFunction(intrin_name)) {
                    vector<llvm::Type *> arg_types;
                    arg_types.reserve(args.size());
                    for (const Expr &e : args) {
                        arg_types.push_back(llvm_type_of(e.type()));
                    }
                    FunctionType *func_t = FunctionType::get(llvm_type_of(op->type), arg_types, false);
                    llvm::Function::Create(func_t, llvm::Function::ExternalLinkage, intrin_name, module.get());
                }

                Expr equiv = Call::make(op->type, intrin_name, args, Call::PureExtern);
                if (initial_value.defined()) {
                    equiv = binop(initial_value, equiv);
                }
                equiv.accept(this);
            }
            return;
        }
    }

    if (output_lanes == 1 &&
        factor > native_lanes &&
        (use_llvm_vp_intrinsics || (factor % native_lanes == 0))) {
        // It's a total reduction of multiple native
        // vectors. Start by adding the vectors together.
        Expr equiv;
        for (int i = 0; i < factor / native_lanes; i++) {
            Expr next = Shuffle::make_slice(val, i * native_lanes, 1, native_lanes);
            if (equiv.defined()) {
                equiv = binop(equiv, next);
            } else {
                equiv = next;
            }
        }
        equiv = VectorReduce::make(op->op, equiv, 1);
        if (init.defined()) {
            equiv = binop(equiv, init);
        }
        equiv = common_subexpression_elimination(equiv);
        equiv.accept(this);
        return;
    }

    if (factor > 2 && ((factor & 1) == 0)) {
        // Factor the reduce into multiple stages. If we're going to
        // be widening the type by 4x or more we should also factor the
        // widening into multiple stages.
        Type intermediate_type = op->value.type().with_lanes(op->value.type().lanes() / 2);
        Expr equiv = VectorReduce::make(op->op, op->value, intermediate_type.lanes());
        if (op->op == VectorReduce::Add &&
            (op->type.is_int() || op->type.is_uint()) &&
            op->type.bits() >= 32) {
            Type narrower_type = op->value.type().narrow().narrow();
            Expr narrower = lossless_cast(narrower_type, op->value);
            if (!narrower.defined() && narrower_type.is_int()) {
                // Maybe we can narrow to an unsigned int instead.
                narrower_type = narrower_type.with_code(Type::UInt);
                narrower = lossless_cast(narrower_type, op->value);
            }
            if (narrower.defined()) {
                // Widen it by 2x before the horizontal add
                narrower = cast(narrower.type().widen(), narrower);
                equiv = VectorReduce::make(op->op, narrower, intermediate_type.lanes());
                // Then widen it by 2x again afterwards
                equiv = cast(intermediate_type, equiv);
            }
        }
        equiv = VectorReduce::make(op->op, equiv, op->type.lanes());
        if (init.defined()) {
            equiv = binop(equiv, init);
        }
        equiv = common_subexpression_elimination(equiv);
        codegen(equiv);
        return;
    }

    // Extract each slice and combine
    Expr equiv = init;
    for (int i = 0; i < factor; i++) {
        Expr next = Shuffle::make_slice(val, i, factor, val.type().lanes() / factor);
        if (equiv.defined()) {
            equiv = binop(equiv, next);
        } else {
            equiv = next;
        }
    }
    equiv = common_subexpression_elimination(equiv);
    codegen(equiv);
}  // namespace Internal

void CodeGen_LLVM::visit(const Atomic *op) {
    if (!op->mutex_name.empty()) {
        internal_assert(!inside_atomic_mutex_node)
            << "Nested atomic mutex locks detected. This might causes a deadlock.\n";
        ScopedValue<bool> old_inside_atomic_mutex_node(inside_atomic_mutex_node, true);
        // Mutex locking & unlocking are handled by function calls generated by previous lowering passes.
        codegen(op->body);
    } else {
        // Issue atomic stores.
        ScopedValue<bool> old_emit_atomic_stores(emit_atomic_stores, true);
        codegen(op->body);
    }
}

Value *CodeGen_LLVM::create_alloca_at_entry(llvm::Type *t, int n, bool zero_initialize, const string &name) {
    IRBuilderBase::InsertPointGuard insert_point_guard(*builder);
    BasicBlock *entry = &builder->GetInsertBlock()->getParent()->getEntryBlock();
    if (entry->empty()) {
        builder->SetInsertPoint(entry);
    } else {
        builder->SetInsertPoint(entry->getFirstInsertionPt());
    }
    Value *size = ConstantInt::get(i32_t, n);
    AllocaInst *ptr = builder->CreateAlloca(t, size, name);
    int align = native_vector_bits() / 8;
    const llvm::DataLayout &d = module->getDataLayout();
    TypeSize sizeof_t = d.getTypeAllocSize(t);
    int allocated_size = n * sizeof_t.getKnownMinValue();
    if (sizeof_t.isScalable() && effective_vscale > 0) {
        allocated_size *= effective_vscale;
    }
    if (t->isVectorTy() || n > 1) {
        ptr->setAlignment(llvm::Align(align));
    }
    requested_alloca_total += allocated_size;

    if (zero_initialize) {
        if (n == 1) {
            builder->CreateStore(Constant::getNullValue(t), ptr);
        } else {
            builder->CreateMemSet(ptr, Constant::getNullValue(t), n, llvm::Align(align));
        }
    }
    return ptr;
}

Value *CodeGen_LLVM::get_user_context() const {
    Value *ctx = sym_get("__user_context", false);
    if (!ctx) {
        ctx = ConstantPointerNull::get(ptr_t);  // void*
    }
    return ctx;
}

llvm::Function *CodeGen_LLVM::get_llvm_intrin(llvm::Type *ret_type, const std::string &name, const std::vector<llvm::Type *> &arg_types) {
    llvm::Function *intrin = module->getFunction(name);
    if (!intrin) {
        FunctionType *func_t = FunctionType::get(ret_type, arg_types, false);
        intrin = llvm::Function::Create(func_t, llvm::Function::ExternalLinkage, name, module.get());
        intrin->setCallingConv(CallingConv::C);
    }
    return intrin;
}

llvm::Function *CodeGen_LLVM::get_llvm_intrin(const Type &ret_type, const std::string &name, const std::vector<Type> &arg_types, bool scalars_are_vectors) {
    llvm::Function *intrin = module->getFunction(name);
    if (intrin) {
        return intrin;
    }

    vector<llvm::Type *> llvm_arg_types(arg_types.size());
    for (size_t i = 0; i < arg_types.size(); i++) {
        llvm_arg_types[i] = llvm_type_of(arg_types[i]);
        if (arg_types[i].is_scalar() && scalars_are_vectors) {
            llvm_arg_types[i] = get_vector_type(llvm_arg_types[i], 1);
        }
    }

    llvm::Type *llvm_ret_type = llvm_type_of(ret_type);
    if (ret_type.is_scalar() && scalars_are_vectors) {
        llvm_ret_type = get_vector_type(llvm_ret_type, 1);
    }
    return get_llvm_intrin(llvm_ret_type, name, llvm_arg_types);
}

llvm::Function *CodeGen_LLVM::declare_intrin_overload(const std::string &name, const Type &ret_type, const std::string &impl_name, std::vector<Type> arg_types, bool scalars_are_vectors) {
    llvm::Function *intrin = get_llvm_intrin(ret_type, impl_name, arg_types, scalars_are_vectors);
    internal_assert(intrin);
    intrinsics[name].emplace_back(ret_type, std::move(arg_types), intrin);
    return intrin;
}

void CodeGen_LLVM::declare_intrin_overload(const std::string &name, const Type &ret_type, llvm::Function *impl, std::vector<Type> arg_types) {
    internal_assert(impl);
    intrinsics[name].emplace_back(ret_type, std::move(arg_types), impl);
}

Value *CodeGen_LLVM::call_overloaded_intrin(const Type &result_type, const std::string &name, const std::vector<Expr> &args) {
    return call_overloaded_intrin(result_type, name, args, intrinsics);
}

Value *CodeGen_LLVM::call_overloaded_intrin(const Type &result_type, const std::string &name, const std::vector<Expr> &args,
                                            const IntrinsicsMap &overloaded_intrinsics) {

    constexpr int debug_level = 4;

    debug(debug_level) << "call_overloaded_intrin: " << result_type << " " << name << "(";
    const char *comma = "";
    for (const Expr &i : args) {
        debug(debug_level) << comma << i;
        comma = ", ";
    }
    debug(debug_level) << ")\n";

    const auto impls_i = overloaded_intrinsics.find(name);
    if (impls_i == overloaded_intrinsics.end()) {
        debug(debug_level) << "No intrinsic " << name << "\n";
        return nullptr;
    }

    const Intrinsic *resolved = nullptr;
    for (const Intrinsic &overload : impls_i->second) {
        debug(debug_level) << "Considering candidate " << overload.result_type << "(";
        const char *comma = "";
        for (const auto &i : overload.arg_types) {
            debug(debug_level) << comma << i;
            comma = ", ";
        }
        debug(debug_level) << ")\n";
        if (overload.arg_types.size() != args.size()) {
            debug(debug_level) << "Wrong number of arguments\n";
            continue;
        }

        if (overload.result_type.element_of() != result_type.element_of()) {
            debug(debug_level) << "Wrong result type\n";
            continue;
        }

        bool match = true;
        for (int i = 0; i < (int)overload.arg_types.size(); i++) {
            if (args[i].type().is_scalar()) {
                // Allow lossless casting for scalar arguments, and
                // allow broadcasting to vector arguments.
                if (!lossless_cast(overload.arg_types[i].element_of(), args[i]).defined()) {
                    match = false;
                    debug(debug_level) << "Cannot promote scalar argument " << i << "\n";
                    break;
                }
            } else {
                int required_lanes = result_type.lanes() * overload.arg_types[i].lanes() / overload.result_type.lanes();
                if (required_lanes != args[i].type().lanes()) {
                    match = false;
                    debug(debug_level) << "Need " << required_lanes << " lanes for argument " << i << "\n";
                    break;
                }

                // Vector arguments must be exact.
                if (overload.arg_types[i].element_of() != args[i].type().element_of()) {
                    match = false;
                    debug(debug_level) << "Vector types not equal " << i << "\n";
                    break;
                }
            }
        }
        if (!match) {
            continue;
        }

        if (!resolved) {
            debug(debug_level) << "Resolved!\n";
            resolved = &overload;
        } else {
            if (resolved->result_type.lanes() < result_type.lanes()) {
                // The current match is smaller than the result type. Take the bigger intrinsic.
                if (overload.result_type.lanes() > resolved->result_type.lanes()) {
                    debug(debug_level) << "Replaced with bigger intrinsic\n";
                    resolved = &overload;
                }
            } else {
                // The current match is bigger than the result type. If the current candidate is also bigger,
                // but smaller than the current match, take it instead.
                if (overload.result_type.lanes() >= result_type.lanes() && overload.result_type.lanes() < resolved->result_type.lanes()) {
                    debug(debug_level) << "Replaced with smaller intrinsic\n";
                    resolved = &overload;
                }
            }
        }
    }

    if (resolved) {
        std::vector<Expr> promoted_args;
        promoted_args.reserve(args.size());
        for (size_t i = 0; i < args.size(); i++) {
            Expr promoted_arg = args[i];
            if (args[i].type().is_scalar()) {
                promoted_arg = lossless_cast(resolved->arg_types[i].element_of(), promoted_arg);
            }
            if (resolved->arg_types[i].is_vector() && args[i].type().is_scalar() && result_type.lanes() > 1) {
                // We're passing a scalar to a vector argument, broadcast it.
                promoted_args.emplace_back(Broadcast::make(promoted_arg, result_type.lanes()));
            } else {
                promoted_args.emplace_back(promoted_arg);
            }
            internal_assert(promoted_args.back().defined());
        }
        return call_intrin(result_type, resolved->result_type.lanes(), resolved->impl, promoted_args);
    } else {
        debug(debug_level) << "Unresolved intrinsic " << name << "\n";
    }
    return nullptr;
}

Value *CodeGen_LLVM::call_intrin(const Type &result_type, int intrin_lanes,
                                 const string &name, vector<Expr> args) {
    vector<Value *> arg_values(args.size());
    for (size_t i = 0; i < args.size(); i++) {
        arg_values[i] = codegen(args[i]);
    }

    llvm::Type *t = llvm_type_of(result_type);

    return call_intrin(t,
                       intrin_lanes,
                       name, arg_values, isa<llvm::ScalableVectorType>(t));
}

Value *CodeGen_LLVM::call_intrin(const Type &result_type, int intrin_lanes,
                                 llvm::Function *intrin, vector<Expr> args) {
    vector<Value *> arg_values(args.size());
    for (size_t i = 0; i < args.size(); i++) {
        arg_values[i] = codegen(args[i]);
    }

    llvm::Type *t = llvm_type_of(result_type);

    return call_intrin(t,
                       intrin_lanes,
                       intrin, arg_values);
}

Value *CodeGen_LLVM::call_intrin(const llvm::Type *result_type, int intrin_lanes,
                                 const string &name, vector<Value *> arg_values,
                                 bool scalable_vector_result, bool is_reduction) {
    auto fix_vector_lanes_of_type = [&](const llvm::Type *t) {
        if (intrin_lanes == 1 || is_reduction) {
            return t->getScalarType();
        } else {
            if (scalable_vector_result && effective_vscale != 0) {
                return get_vector_type(result_type->getScalarType(),
                                       intrin_lanes / effective_vscale, VectorTypeConstraint::VScale);
            } else {
                return get_vector_type(result_type->getScalarType(),
                                       intrin_lanes, VectorTypeConstraint::Fixed);
            }
        }
    };

    llvm::Function *fn = module->getFunction(name);
    if (!fn) {
        vector<llvm::Type *> arg_types(arg_values.size());
        for (size_t i = 0; i < arg_values.size(); i++) {
            llvm::Type *t = arg_values[i]->getType();
            arg_types[i] = fix_vector_lanes_of_type(t);
        }

        llvm::Type *intrinsic_result_type = fix_vector_lanes_of_type(result_type);
        FunctionType *func_t = FunctionType::get(intrinsic_result_type, arg_types, false);
        fn = llvm::Function::Create(func_t, llvm::Function::ExternalLinkage, name, module.get());
        fn->setCallingConv(CallingConv::C);
    }

    return call_intrin(result_type, intrin_lanes, fn, arg_values, is_reduction);
}

Value *CodeGen_LLVM::call_intrin(const llvm::Type *result_type, int intrin_lanes,
                                 llvm::Function *intrin, vector<Value *> arg_values,
                                 bool is_reduction) {
    internal_assert(intrin);
    int arg_lanes = 1;
    if (result_type->isVoidTy()) {
        arg_lanes = intrin_lanes;
    } else if (result_type->isVectorTy()) {
        arg_lanes = get_vector_num_elements(result_type);
    }

    if (!is_reduction && intrin_lanes != arg_lanes) {
        // Cut up each arg into appropriately-sized pieces, call the
        // intrinsic on each, then splice together the results.
        vector<Value *> results;
        for (int start = 0; start < arg_lanes; start += intrin_lanes) {
            vector<Value *> args;
            for (size_t i = 0; i < arg_values.size(); i++) {
                int arg_i_lanes = 1;
                if (arg_values[i]->getType()->isVectorTy()) {
                    arg_i_lanes = get_vector_num_elements(arg_values[i]->getType());
                }

                if (arg_i_lanes >= arg_lanes) {
                    // Horizontally reducing intrinsics may have
                    // arguments that have more lanes than the
                    // result. Assume that they horizontally reduce
                    // neighboring elements...
                    int reduce = arg_i_lanes / arg_lanes;
                    args.push_back(slice_vector(arg_values[i], start * reduce, intrin_lanes * reduce));
                } else if (arg_i_lanes == 1) {
                    if (intrin->getFunctionType()->getParamType(i)->isVectorTy()) {
                        // It's a scalar argument to a vector parameter. Broadcast it.
                        // Overwriting the parameter means this only happens once.
                        arg_values[i] = create_broadcast(arg_values[i], intrin_lanes);
                    } else {
                        // It's a scalar arg to an intrinsic that returns
                        // a vector. Replicate it over the slices.
                    }
                    args.push_back(arg_values[i]);
                } else {
                    internal_error << "Argument in call_intrin has " << arg_i_lanes
                                   << " with result type having " << arg_lanes << "\n";
                }
            }

            llvm::Type *result_slice_type =
                get_vector_type(result_type->getScalarType(), intrin_lanes);

            results.push_back(call_intrin(result_slice_type, intrin_lanes, intrin, args));
        }
        Value *result = concat_vectors(results);
        return slice_vector(result, 0, arg_lanes);
    }

    llvm::FunctionType *intrin_type = intrin->getFunctionType();
    for (int i = 0; i < (int)arg_values.size(); i++) {
        llvm::Type *arg_type = arg_values[i]->getType();
        llvm::Type *formal_param_type = intrin_type->getParamType(i);
        if (arg_type != formal_param_type) {
            bool both_vectors = isa<VectorType>(arg_type) && isa<VectorType>(formal_param_type);
            bool arg_is_fixed = isa<FixedVectorType>(arg_type);
            bool formal_is_fixed = isa<FixedVectorType>(formal_param_type);

            // Apparently the bitcast in the else branch below can
            // change the scalar type and vector length together so
            // long as the total bits are the same. E.g. on HVX,
            // <128 x i16> to <64 x i32>.  This is probably a bug, but
            // it seems to be allowed so it is also supported in the
            // fixed/vscale matching path.
            if (both_vectors && (arg_is_fixed != formal_is_fixed) && (effective_vscale != 0)) {
                bool scalar_types_match = arg_type->getScalarType() == formal_param_type->getScalarType();
                if (arg_is_fixed && !scalar_types_match) {
                    unsigned fixed_count = dyn_cast<llvm::VectorType>(formal_param_type)->getElementCount().getKnownMinValue() * effective_vscale;
                    llvm::Type *match_scalar_type = llvm::VectorType::get(formal_param_type->getScalarType(), fixed_count, false);
                    arg_values[i] = builder->CreateBitCast(arg_values[i], match_scalar_type);
                }
                llvm::ElementCount ec = dyn_cast<VectorType>(arg_values[i]->getType())->getElementCount();
                int mid_count = formal_is_fixed ? (ec.getKnownMinValue() * effective_vscale) : (ec.getFixedValue() / effective_vscale);
                llvm::Type *match_vector_flavor_type = llvm::VectorType::get(arg_values[i]->getType()->getScalarType(), mid_count, !formal_is_fixed);
                arg_values[i] = convert_fixed_or_scalable_vector_type(arg_values[i], match_vector_flavor_type);
                if (formal_is_fixed && !scalar_types_match) {
                    arg_values[i] = builder->CreateBitCast(arg_values[i], formal_param_type);
                }
            } else {
                // TODO(https://github.com/halide/Halide/issues/8117): That this
                // can happen is probably a bug. It will crash in module
                // validation for anything LLVM doesn't support. Better to
                // regularize the Halide IR by inserting an intentional cast or
                // to add extra intrinsics patterns. At the very least, some
                // extra validation should be added here.

                // There can be some mismatches in types, such as when passing
                // scalar Halide type T to LLVM vector type <1 x T>.
                arg_values[i] = builder->CreateBitCast(arg_values[i], formal_param_type);
            }
        }
    }

    CallInst *call = builder->CreateCall(intrin, arg_values);
    return call;
}

Value *CodeGen_LLVM::codegen_dynamic_shuffle(const Call *op, int intrin_lanes,
                                             const std::string &intrin, const std::vector<Value *> &tables) {
    internal_assert(op->is_intrinsic(Call::dynamic_shuffle) && op->args.size() == 4);
    llvm::Type *slice_type = get_vector_type(i8_t, intrin_lanes);
    llvm::Function *fn = module->getFunction(intrin);
    if (!fn) {
        vector<llvm::Type *> arg_types;
        arg_types.reserve(tables.size() + 1);
        for (Value *table : tables) {
            arg_types.push_back(table->getType());
        }
        arg_types.push_back(slice_type);
        FunctionType *fn_type = FunctionType::get(slice_type, arg_types, false);
        fn = llvm::Function::Create(fn_type, llvm::Function::ExternalLinkage, intrin, module.get());
        fn->setCallingConv(CallingConv::C);
    }

    const int slices = (op->type.lanes() + intrin_lanes - 1) / intrin_lanes;
    vector<Value *> args;
    args.reserve(tables.size() + 1);
    for (Value *table : tables) {
        args.push_back(concat_vectors(vector<Value *>(slices, table)));
    }
    Expr index = cast(UInt(8, op->args[1].type().lanes()), op->args[1]);
    args.push_back(slice_vector(codegen(index), 0, slices * intrin_lanes));
    Value *result = call_intrin(get_vector_type(i8_t, slices * intrin_lanes), intrin_lanes, fn, args);
    return slice_vector(result, 0, op->type.lanes());
}

Value *CodeGen_LLVM::slice_vector(Value *vec, int start, int size) {
    // Force the arg to be an actual vector
    if (!vec->getType()->isVectorTy()) {
        vec = create_broadcast(vec, 1);
    }

    int vec_lanes = get_vector_num_elements(vec->getType());

    if (start == 0 && size == vec_lanes) {
        return vec;
    }

    if (size == 1) {
        return builder->CreateExtractElement(vec, (uint64_t)start);
    }

    bool is_fixed = isa<FixedVectorType>(vec->getType());

    // TODO(https://github.com/halide/Halide/issues/8118): It is likely worth
    // looking into using llvm.vector.{extract,insert} for this case
    // too. However that would need to be validated performance wise for all
    // architectures.
    if (is_fixed) {
        vector<int> indices(size);
        for (int i = 0; i < size; i++) {
            int idx = start + i;
            if (idx >= 0 && idx < vec_lanes) {
                indices[i] = idx;
            } else {
                indices[i] = -1;
            }
        }
        return shuffle_vectors(vec, indices);
    } else {
        // Extract a fixed vector with all the values in the source.
        // Then insert back into a vector extended to size. This will
        // be a scalable vector if size can be scalable, fixed
        // otherwise.
        llvm::Type *scalar_type = vec->getType()->getScalarType();

        if (scalar_type->isIntegerTy(1)) {
            auto *result_type = cast<VectorType>(get_vector_type(scalar_type, size / effective_vscale, VectorTypeConstraint::VScale));
            return handle_bool_as_i8(vec, result_type, [&](Value *v) {
                return slice_vector(v, start, size);
            });
        }

        int intermediate_lanes = std::min(size, vec_lanes - start);
        llvm::Type *intermediate_type = get_vector_type(scalar_type, intermediate_lanes, VectorTypeConstraint::Fixed);

        vec = builder->CreateExtractVector(intermediate_type, vec, ConstantInt::get(i64_t, start));

        // Insert vector into a poison vector and return.
        int effective_size = is_fixed ? size : (size / effective_vscale);
        llvm::VectorType *result_type = dyn_cast<VectorType>(get_vector_type(scalar_type, effective_size,
                                                                             is_fixed ? VectorTypeConstraint::Fixed : VectorTypeConstraint::VScale));
        Constant *poison = PoisonValue::get(scalar_type);
        llvm::Value *result_vec = ConstantVector::getSplat(result_type->getElementCount(), poison);
        vec = builder->CreateInsertVector(result_type, result_vec, vec, ConstantInt::get(i64_t, 0));

        return vec;
    }
}

Value *CodeGen_LLVM::optimization_fence(Value *v) {
    llvm::Type *t = v->getType();
    if (t->isScalableTy()) {
        // Convert to fixed, fence, convert back.
        Value *fixed = scalable_to_fixed_vector_type(v);
        fixed = optimization_fence(fixed);
        return fixed_to_scalable_vector_type(fixed);
    }
    const int bits = t->getPrimitiveSizeInBits();
    if (bits % 32) {
        const int lanes = get_vector_num_elements(t);
        const int element_bits = t->getScalarSizeInBits();
        const int lanes_per_32_bits = 32 / element_bits;
        const int padded_lanes = align_up(lanes, lanes_per_32_bits);
        v = slice_vector(v, 0, padded_lanes);
        v = optimization_fence(v);
        v = slice_vector(v, 0, lanes);
        return v;
    }
    llvm::Type *float_type = get_vector_type(f32_t, bits / 32, VectorTypeConstraint::Fixed);
    v = builder->CreateBitCast(v, float_type);
    v = builder->CreateArithmeticFence(v, float_type);
    return builder->CreateBitCast(v, t);
}

Value *CodeGen_LLVM::concat_vectors(const vector<Value *> &v) {
    if (v.size() == 1) {
        return v[0];
    }

    internal_assert(!v.empty());

    vector<Value *> vecs = v;

    // Force them all to be actual vectors
    for (Value *&val : vecs) {
        if (!val->getType()->isVectorTy()) {
            val = create_broadcast(val, 1);
        }
    }

    while (vecs.size() > 1) {
        vector<Value *> new_vecs;

        for (size_t i = 0; i < vecs.size() - 1; i += 2) {
            Value *v1 = vecs[i];
            Value *v2 = vecs[i + 1];

            int w1 = get_vector_num_elements(v1->getType());
            int w2 = get_vector_num_elements(v2->getType());

            // Possibly pad one of the vectors to match widths.
            if (w1 < w2) {
                v1 = slice_vector(v1, 0, w2);
            } else if (w2 < w1) {
                v2 = slice_vector(v2, 0, w1);
            }
            int w_matched = std::max(w1, w2);

            if (v1->getType() != v2->getType()) {
                // arbitrary decision here to convert v2 to type of v1 rather than
                // target fixed or scalable.
                v2 = convert_fixed_or_scalable_vector_type(v2, v1->getType());
            }
            internal_assert(v1->getType() == v2->getType());

            vector<int> indices(w1 + w2);
            for (int i = 0; i < w1; i++) {
                indices[i] = i;
            }
            for (int i = 0; i < w2; i++) {
                indices[w1 + i] = w_matched + i;
            }

            Value *merged = shuffle_vectors(v1, v2, indices);

            new_vecs.push_back(merged);
        }

        // If there were an odd number of them, we need to also push
        // the one that didn't get merged.
        if (vecs.size() & 1) {
            new_vecs.push_back(vecs.back());
        }

        vecs.swap(new_vecs);
    }

    return vecs[0];
}

Value *CodeGen_LLVM::reverse_vector(llvm::Value *vec) {
    if (effective_vscale > 0) {
        return builder->CreateVectorReverse(vec);
    } else {
        const int lanes = get_vector_num_elements(vec->getType());
        vector<int> indices(lanes);
        for (int i = 0; i < lanes; i++) {
            indices[i] = lanes - 1 - i;
        }
        return shuffle_vectors(vec, indices);
    }
}

Value *CodeGen_LLVM::shuffle_vectors(Value *a, Value *b,
                                     const std::vector<int> &indices) {
    if (isa<llvm::ScalableVectorType>(a->getType())) {
        a = scalable_to_fixed_vector_type(a);
    }
    if (isa<llvm::ScalableVectorType>(b->getType())) {
        b = scalable_to_fixed_vector_type(b);
    }
    if (!a->getType()->isVectorTy()) {
        a = create_broadcast(a, 1);
        b = create_broadcast(b, 1);
    }
    // Check for type identity *after* normalizing to fixed vectors
    internal_assert(a->getType() == b->getType());
    vector<Constant *> llvm_indices(indices.size());
    for (size_t i = 0; i < llvm_indices.size(); i++) {
        if (indices[i] >= 0) {
            internal_assert(indices[i] < get_vector_num_elements(a->getType()) * 2);
            llvm_indices[i] = ConstantInt::get(i32_t, indices[i]);
        } else {
            // Only let -1 be undef.
            internal_assert(indices[i] == -1);
            llvm_indices[i] = PoisonValue::get(i32_t);
        }
    }
    return builder->CreateShuffleVector(a, b, ConstantVector::get(llvm_indices));
}

Value *CodeGen_LLVM::shuffle_vectors(Value *a, const std::vector<int> &indices) {
    Value *b = PoisonValue::get(a->getType());
    return shuffle_vectors(a, b, indices);
}

std::pair<llvm::Function *, int> CodeGen_LLVM::find_vector_runtime_function(const std::string &name, int lanes) {
    // Check if a vector version of the function already
    // exists at some useful width. We use the naming
    // convention that a N-wide version of a function foo is
    // called fooxN. All of our intrinsics are power-of-two
    // sized, so starting at the first power of two >= the
    // vector width, we'll try all powers of two in decreasing
    // order.
    vector<int> sizes_to_try;
    int l = 1;
    while (l < lanes) {
        l *= 2;
    }

    // This will be 1 for non-vscale architectures.
    int vscale_divisor = std::max(effective_vscale, 1);
    for (int i = l; i > vscale_divisor; i /= 2) {
        sizes_to_try.push_back(i / vscale_divisor);
    }

    // If none of those match, we'll also try doubling
    // the lanes up to the next power of two (this is to catch
    // cases where we're a 64-bit vector and have a 128-bit
    // vector implementation).
    sizes_to_try.push_back(l * 2);

    std::string vec_prefix = effective_vscale != 0 ? "nx" : "x";
    for (int l : sizes_to_try) {
        llvm::Function *vec_fn = module->getFunction(name + vec_prefix + std::to_string(l));
        if (vec_fn) {
            return {vec_fn, l * vscale_divisor};
        }
    }

    return {nullptr, 0};
}

bool CodeGen_LLVM::supports_atomic_add(const Type &t) const {
    return t.is_int_or_uint();
}

bool CodeGen_LLVM::use_pic() const {
    // PIC is meaningless on 32-bit Windows. Position independence is handled
    // by the PE/COFF linker via base relocations, not by the compiler via
    // GOT/PLT. On 64-bit Windows, Reloc::PIC_ causes LLVM to emit RIP-relative
    // addressing which avoids ADDR32 relocations that are incompatible
    // with /LARGEADDRESSAWARE.
    // See: https://github.com/llvm/llvm-project/pull/137643
    if (target.os == Target::Windows && target.bits == 32) {
        return false;
    }
    return true;
}

std::string CodeGen_LLVM::mabi() const {
    return "";
}

bool CodeGen_LLVM::supports_call_as_float16(const Call *op) const {
    return false;
}

llvm::Value *CodeGen_LLVM::simple_call_intrin(const std::string &intrin,
                                              const std::vector<llvm::Value *> &args,
                                              llvm::Type *result_type) {
    llvm::Function *function = module->getFunction(intrin);

    if (!function) {
        vector<llvm::Type *> arg_types(args.size());
        for (size_t i = 0; i < args.size(); i++) {
            arg_types[i] = args[i]->getType();
        }

        FunctionType *func_t = FunctionType::get(result_type, arg_types, false);
        function = llvm::Function::Create(func_t, llvm::Function::ExternalLinkage, intrin, module.get());
        function->setCallingConv(CallingConv::C);
    }

    return builder->CreateCall(function, args);
}

// TODO: Change the one remaining call to this method to use convert_fixed_or_scalable_vector_type and
// remove this_method, fixed_to_scalable_vector_type, and scalable_to_fixed_vector_type
llvm::Value *CodeGen_LLVM::normalize_fixed_scalable_vector_type(llvm::Type *desired_type, llvm::Value *result) {
    llvm::Type *actual_type = result->getType();

    if (isa<llvm::FixedVectorType>(actual_type) &&
        isa<llvm::ScalableVectorType>(desired_type)) {
        const llvm::FixedVectorType *fixed = cast<llvm::FixedVectorType>(actual_type);
        const llvm::ScalableVectorType *scalable = cast<llvm::ScalableVectorType>(desired_type);
        if (fixed->getElementType() == scalable->getElementType()) {
            return fixed_to_scalable_vector_type(result);
        }
    } else if (isa<llvm::FixedVectorType>(desired_type) &&
               isa<llvm::ScalableVectorType>(actual_type)) {
        const llvm::ScalableVectorType *scalable = cast<llvm::ScalableVectorType>(actual_type);
        const llvm::FixedVectorType *fixed = cast<llvm::FixedVectorType>(desired_type);
        if (fixed->getElementType() == scalable->getElementType()) {
            return scalable_to_fixed_vector_type(result);
        }
    }

    return result;
}

llvm::Value *CodeGen_LLVM::match_vector_type_scalable(llvm::Value *value, VectorTypeConstraint constraint) {
    if (constraint == VectorTypeConstraint::None) {
        return value;
    }

    llvm::Type *value_type = value->getType();
    if (!isa<VectorType>(value_type)) {
        return value;
    }

    bool value_fixed = isa<llvm::FixedVectorType>(value_type);
    bool guide_fixed = (constraint == VectorTypeConstraint::Fixed);
    if (value_fixed != guide_fixed) {
        int value_scaled_elements = get_vector_num_elements(value_type);
        if (!guide_fixed) {
            value_scaled_elements /= effective_vscale;
        }
        llvm::Type *desired_type = get_vector_type(value_type->getScalarType(), value_scaled_elements,
                                                   guide_fixed ? VectorTypeConstraint::Fixed : VectorTypeConstraint::VScale);
        value = convert_fixed_or_scalable_vector_type(value, desired_type);
    }

    return value;
}

llvm::Value *CodeGen_LLVM::match_vector_type_scalable(llvm::Value *value, llvm::Type *guide_type) {
    if (!isa<llvm::VectorType>(guide_type)) {
        return value;
    }
    return match_vector_type_scalable(value, isa<FixedVectorType>(guide_type) ? VectorTypeConstraint::Fixed : VectorTypeConstraint::VScale);
}

llvm::Value *CodeGen_LLVM::match_vector_type_scalable(llvm::Value *value, llvm::Value *guide) {
    return match_vector_type_scalable(value, guide->getType());
}

llvm::Value *CodeGen_LLVM::handle_bool_as_i8(llvm::Value *arg, llvm::VectorType *result_i1_type,
                                             const std::function<llvm::Value *(llvm::Value *)> &fn) {
    auto *arg_vty = cast<llvm::VectorType>(arg->getType());
    bool scalable = isa<llvm::ScalableVectorType>(arg_vty);
    int min_elts = scalable ? cast<llvm::ScalableVectorType>(arg_vty)->getMinNumElements() : cast<llvm::FixedVectorType>(arg_vty)->getNumElements();
    auto constraint = scalable ? VectorTypeConstraint::VScale : VectorTypeConstraint::Fixed;
    llvm::Type *arg_i8 = get_vector_type(i8_t, min_elts, constraint);
    llvm::Value *widened = builder->CreateZExt(arg, arg_i8);
    llvm::Value *result = fn(widened);
    return builder->CreateTrunc(result, result_i1_type);
}

llvm::Value *CodeGen_LLVM::convert_fixed_or_scalable_vector_type(llvm::Value *arg,
                                                                 llvm::Type *desired_type) {
    llvm::Type *arg_type = arg->getType();
    // If types are already equal or neither is a vector type, do nothing.
    if (arg_type == desired_type || !(arg_type->isVectorTy() || desired_type->isVectorTy())) {
        return arg;
    }

    internal_assert(arg_type->getScalarType() == desired_type->getScalarType());

    if (arg_type->isVectorTy() && desired_type->isVectorTy() &&
        arg_type->getScalarType()->isIntegerTy(1)) {
        bool dst_scalable = isa<llvm::ScalableVectorType>(desired_type);
        int dst_elts = get_vector_num_elements(desired_type);
        llvm::Type *dst_i8 = get_vector_type(i8_t, dst_scalable ? dst_elts / effective_vscale : dst_elts,
                                             dst_scalable ? VectorTypeConstraint::VScale : VectorTypeConstraint::Fixed);
        return handle_bool_as_i8(arg, cast<VectorType>(desired_type), [&](Value *v) {
            return convert_fixed_or_scalable_vector_type(v, dst_i8);
        });
    }

    if (!arg_type->isVectorTy()) {
        arg = create_broadcast(arg, 1);
        arg_type = arg->getType();
    }
    llvm::Type *result_type = desired_type;
    if (!result_type->isVectorTy()) {
        result_type = get_vector_type(result_type, 1);
    }

    int arg_elements = get_vector_num_elements(arg_type);
    int result_elements = get_vector_num_elements(result_type);

    bool use_insert;
    if (isa<llvm::FixedVectorType>(arg_type) &&
        isa<llvm::ScalableVectorType>(result_type)) {
        use_insert = true;
        if (arg_elements > result_elements) {
            arg = slice_vector(arg, 0, result_elements);
        }
        arg_elements = result_elements;
    } else if (isa<llvm::FixedVectorType>(result_type) &&
               isa<llvm::ScalableVectorType>(arg_type)) {
        use_insert = false;
        if (arg_elements < result_elements) {
            arg = slice_vector(arg, 0, result_elements);
        }
        arg_elements = result_elements;
    } else {
        // Use extract to make smaller, insert to make bigger.
        // A somewhat arbitrary decision.
        use_insert = (arg_elements < result_elements);
    }

    std::string intrin_name = "llvm.vector.";
    intrin_name += use_insert ? "insert" : "extract";
    intrin_name += mangle_llvm_type(result_type);
    intrin_name += mangle_llvm_type(arg_type);

    std::vector<llvm::Value *> args;
    args.reserve(3);

    // Vector insert has takes an argument which is being inserted into as well
    // as a value and index. Extract only takes the value and index.
    if (use_insert) {
        Constant *poison = PoisonValue::get(result_type->getScalarType());
        llvm::ElementCount element_count;
        if (isa<VectorType>(result_type)) {
            element_count = cast<llvm::VectorType>(result_type)->getElementCount();
        } else {
            element_count = ElementCount::getFixed(1);
        }
        llvm::Value *result_vec = ConstantVector::getSplat(element_count, poison);

        args.push_back(result_vec);
    }
    args.push_back(arg);
    args.push_back(ConstantInt::get(i64_t, 0));

    llvm::Value *result = simple_call_intrin(intrin_name, args, result_type);

    if (result_type != desired_type) {
        internal_assert(!desired_type->isVectorTy()) << "Type mismatch should not happen unless result is scalar and requires conversion of single element vector.\n";
        result = builder->CreateExtractElement(result, ConstantInt::get(i32_t, 0));
    }
    return result;
}

llvm::Value *CodeGen_LLVM::fixed_to_scalable_vector_type(llvm::Value *fixed_arg) {
    internal_assert(effective_vscale != 0);
    internal_assert(isa<llvm::FixedVectorType>(fixed_arg->getType()));
    const llvm::FixedVectorType *fixed_type = cast<llvm::FixedVectorType>(fixed_arg->getType());
    internal_assert(fixed_type);
    auto lanes = fixed_type->getNumElements();

    llvm::ScalableVectorType *scalable_type = cast<llvm::ScalableVectorType>(get_vector_type(fixed_type->getElementType(),
                                                                                             lanes / effective_vscale, VectorTypeConstraint::VScale));
    internal_assert(fixed_type);

    internal_assert(fixed_type->getElementType() == scalable_type->getElementType());
    internal_assert(lanes == (scalable_type->getMinNumElements() * effective_vscale));

    if (fixed_type->getElementType()->isIntegerTy(1)) {
        return handle_bool_as_i8(fixed_arg, scalable_type, [&](Value *v) {
            return fixed_to_scalable_vector_type(v);
        });
    }

    // E.g. <vscale x 2 x i64> llvm.vector.insert.nxv2i64.v4i64(<vscale x 2 x i64>, <4 x i64>, i64)
    const char *type_designator;
    if (fixed_type->getElementType()->isIntegerTy()) {
        type_designator = "i";
    } else {
        type_designator = "f";
    }
    std::string intrin = "llvm.vector.insert.nxv" + std::to_string(scalable_type->getMinNumElements());
    intrin += type_designator;
    std::string bits_designator = std::to_string(fixed_type->getScalarSizeInBits());
    intrin += bits_designator;
    intrin += ".v" + std::to_string(lanes) + type_designator + bits_designator;
    Constant *poison = PoisonValue::get(scalable_type->getElementType());
    llvm::Value *result_vec = ConstantVector::getSplat(scalable_type->getElementCount(), poison);

    std::vector<llvm::Value *> args;
    args.push_back(result_vec);
    args.push_back(fixed_arg);
    args.push_back(ConstantInt::get(i64_t, 0));

    return simple_call_intrin(intrin, args, scalable_type);
}

llvm::Value *CodeGen_LLVM::scalable_to_fixed_vector_type(llvm::Value *scalable_arg) {
    internal_assert(effective_vscale != 0);
    internal_assert(isa<llvm::ScalableVectorType>(scalable_arg->getType()));
    const llvm::ScalableVectorType *scalable_type = cast<llvm::ScalableVectorType>(scalable_arg->getType());
    internal_assert(scalable_type);

    llvm::FixedVectorType *fixed_type = cast<llvm::FixedVectorType>(get_vector_type(scalable_type->getElementType(),
                                                                                    scalable_type->getMinNumElements() * effective_vscale, VectorTypeConstraint::Fixed));
    internal_assert(fixed_type);

    internal_assert(fixed_type->getElementType() == scalable_type->getElementType());
    internal_assert(fixed_type->getNumElements() == (scalable_type->getMinNumElements() * effective_vscale));

    if (scalable_type->getElementType()->isIntegerTy(1)) {
        return handle_bool_as_i8(scalable_arg, fixed_type, [&](Value *v) {
            return scalable_to_fixed_vector_type(v);
        });
    }

    // E.g. <64 x i8> @llvm.vector.extract.v64i8.nxv8i8(<vscale x 8 x i8> %vresult, i64 0)
    const char *type_designator;
    if (scalable_type->getElementType()->isIntegerTy()) {
        type_designator = "i";
    } else {
        type_designator = "f";
    }
    std::string bits_designator = std::to_string(fixed_type->getScalarSizeInBits());
    std::string intrin = "llvm.vector.extract.v" + std::to_string(fixed_type->getNumElements()) + type_designator + bits_designator;
    intrin += ".nxv" + std::to_string(scalable_type->getMinNumElements()) + type_designator + bits_designator;
    std::vector<llvm::Value *> args;
    args.push_back(scalable_arg);
    args.push_back(ConstantInt::get(i64_t, 0));

    return simple_call_intrin(intrin, args, fixed_type);
}

int CodeGen_LLVM::get_vector_num_elements(const llvm::Type *t) {
    if (isa<llvm::FixedVectorType>(t)) {
        const auto *vt = cast<llvm::FixedVectorType>(t);
        return vt->getNumElements();
    } else if (isa<llvm::ScalableVectorType>(t)) {
        internal_assert(effective_vscale != 0) << "Scalable vector type encountered without vector_bits being set.\n";
        const auto *vt = cast<llvm::ScalableVectorType>(t);
        return vt->getMinNumElements() * effective_vscale;
    } else {
        return 1;
    }
}

int CodeGen_LLVM::get_vector_num_elements(const llvm::Value *v) {
    return get_vector_num_elements(v->getType());
}

llvm::Type *CodeGen_LLVM::llvm_type_of(LLVMContext *c, Halide::Type t,
                                       int effective_vscale) const {
    if (t.lanes() == 1) {
        if (t.is_struct()) {
            return llvm::ArrayType::get(llvm::Type::getInt8Ty(*c), t.bytes());
        }
        if (t.is_float() && !t.is_bfloat()) {
            switch (t.bits()) {
            case 16:
                return llvm::Type::getHalfTy(*c);
            case 32:
                return llvm::Type::getFloatTy(*c);
            case 64:
                return llvm::Type::getDoubleTy(*c);
            default:
                internal_error << "There is no llvm type matching this floating-point bit width: " << t << "\n";
                return nullptr;
            }
        } else if (t.is_handle()) {
            return llvm::PointerType::getUnqual(*c);
        } else {
            return llvm::Type::getIntNTy(*c, t.bits());
        }
    } else {
        llvm::Type *element_type = llvm_type_of(c, t.element_of(), 0);
        return get_vector_type(element_type, t.lanes());
    }
}

llvm::Type *CodeGen_LLVM::get_vector_type(llvm::Type *t, int n,
                                          VectorTypeConstraint type_constraint) const {
    if (t->isVoidTy()) {
        return t;
    }

    bool scalable = false;
    switch (type_constraint) {
    case VectorTypeConstraint::None:
        if (effective_vscale > 0) {
            scalable = (n % effective_vscale) == 0;
            if (scalable) {
                n = n / effective_vscale;
            }
        }
        break;
    case VectorTypeConstraint::Fixed:
        scalable = false;
        break;
    case VectorTypeConstraint::VScale:
        scalable = true;
        break;
    default:
        internal_error << "Impossible";
        break;
    }

    return VectorType::get(t, n, scalable);
}

llvm::Constant *CodeGen_LLVM::get_splat(int lanes, llvm::Constant *value,
                                        VectorTypeConstraint type_constraint) const {
    bool scalable = false;
    switch (type_constraint) {
    case VectorTypeConstraint::None:
        if (effective_vscale > 0) {
            bool wide_enough = (lanes / effective_vscale) > 1;
            scalable = wide_enough && ((lanes % effective_vscale) == 0);
            if (scalable) {
                lanes = lanes / effective_vscale;
            }
        }
        break;
    case VectorTypeConstraint::Fixed:
        scalable = false;
        break;
    case VectorTypeConstraint::VScale:
        scalable = true;
        break;
    }

    llvm::ElementCount ec = scalable ? llvm::ElementCount::getScalable(lanes) :
                                       llvm::ElementCount::getFixed(lanes);
    return ConstantVector::getSplat(ec, value);
}

bool CodeGen_LLVM::is_scalable_vector(llvm::Value *v) const {
    return isa<ScalableVectorType>(v->getType());
}

std::string CodeGen_LLVM::mangle_llvm_type(llvm::Type *type) {
    std::string type_string = ".";
    if (isa<llvm::ScalableVectorType>(type)) {
        const auto *vt = cast<llvm::ScalableVectorType>(type);
        type_string += "nxv" + std::to_string(vt->getMinNumElements());
        type = type->getScalarType();
    } else if (isa<llvm::FixedVectorType>(type)) {
        const auto *vt = cast<llvm::FixedVectorType>(type);
        type_string += "v" + std::to_string(vt->getNumElements());
        type = type->getScalarType();
    }

    if (isa<PointerType>(type)) {
        const auto *vt = cast<llvm::PointerType>(type);
        type_string += "p" + std::to_string(vt->getAddressSpace());
    } else if (type->isIntegerTy()) {
        type_string += "i" + std::to_string(type->getScalarSizeInBits());
    } else if (type->isFloatingPointTy()) {
        type_string += "f" + std::to_string(type->getScalarSizeInBits());
    } else {
        std::string type_name;
        llvm::raw_string_ostream type_name_stream(type_name);
        type->print(type_name_stream, true);
        internal_error << "Attempt to mangle unknown LLVM type " << type_name << "\n";
    }
    return type_string;
}

bool CodeGen_LLVM::try_vector_predication_intrinsic(const std::string &name, VPResultType result_type,
                                                    int32_t length, MaskVariant mask, std::vector<VPArg> vp_args) {
    if (!use_llvm_vp_intrinsics) {
        return false;
    }

    llvm::Type *llvm_result_type = result_type.type;
    bool any_scalable = isa<llvm::ScalableVectorType>(llvm_result_type);
    bool any_fixed = isa<llvm::FixedVectorType>(llvm_result_type);
    bool result_is_vector_type = any_scalable || any_fixed;
    llvm::Type *base_vector_type = nullptr;
    for (const VPArg &arg : vp_args) {
        llvm::Type *arg_type = arg.value->getType();
        bool scalable = isa<llvm::ScalableVectorType>(arg_type);
        bool fixed = isa<llvm::FixedVectorType>(arg_type);
        if (base_vector_type == nullptr && (fixed || scalable)) {
            base_vector_type = arg_type;
        }
        any_scalable |= scalable;
        any_fixed |= fixed;
    }
    if (!any_fixed && !any_scalable) {
        return false;
    }
    internal_assert(!(any_scalable && any_fixed)) << "Cannot combine fixed and scalable vectors to vector predication intrinsic.\n";
    if (base_vector_type == nullptr && result_is_vector_type) {
        base_vector_type = llvm_result_type;
    }
    bool is_scalable = any_scalable;

    std::vector<llvm::Value *> args;
    args.reserve(2 + vp_args.size());
    std::vector<string> mangled_types(vp_args.size() + 1);

    for (const VPArg &arg : vp_args) {
        args.push_back(arg.value);
        if (arg.mangle_index) {
            llvm::Type *llvm_type = arg.value->getType();
            mangled_types[arg.mangle_index.value()] = mangle_llvm_type(llvm_type);
        }
    }
    if (result_type.mangle_index) {
        mangled_types[result_type.mangle_index.value()] = mangle_llvm_type(llvm_result_type);
    }

    std::string full_name = name;
    for (const std::string &mangle : mangled_types) {
        full_name += mangle;
    }

    if (!std::holds_alternative<NoMask>(mask)) {
        if (std::holds_alternative<AllEnabledMask>(mask)) {
            internal_assert(base_vector_type) << "Requested all enabled mask without any vector type to use for type/length.\n";
            llvm::ElementCount llvm_vector_ec;
            if (is_scalable) {
                const auto *vt = cast<llvm::ScalableVectorType>(base_vector_type);
                llvm_vector_ec = vt->getElementCount();
            } else {
                const auto *vt = cast<llvm::FixedVectorType>(base_vector_type);
                llvm_vector_ec = vt->getElementCount();
            }
            args.push_back(ConstantVector::getSplat(llvm_vector_ec, ConstantInt::get(i1_t, 1)));
        } else {
            args.push_back(std::get<llvm::Value *>(mask));
        }
    }
    args.push_back(ConstantInt::get(i32_t, length));

    value = simple_call_intrin(full_name, args, llvm_result_type);

    llvm::CallInst *call = dyn_cast<llvm::CallInst>(value);
    for (size_t i = 0; i < vp_args.size(); i++) {
        if (vp_args[i].alignment != 0) {
            call->addParamAttr(i, Attribute::getWithAlignment(*context, llvm::Align(vp_args[i].alignment)));
        }
    }
    return true;
}

bool CodeGen_LLVM::try_vector_predication_comparison(const std::string &name, const Type &result_type,
                                                     MaskVariant mask, llvm::Value *a, llvm::Value *b,
                                                     const char *cmp_op) {
    // Early out to prevent creating useless metadata.
    if (!use_llvm_vp_intrinsics ||
        result_type.is_scalar()) {
        return false;
    }

    internal_assert(result_type.is_bool()) << "Vector predicated comparisons must return bool type.\n";

    llvm::MDBuilder md_builder(*context);
    llvm::Value *md_val = llvm::MetadataAsValue::get(*context, md_builder.createString(cmp_op));
    return try_vector_predication_intrinsic(name, llvm_type_of(result_type), result_type.lanes(), mask,
                                            {VPArg(a, 0), VPArg(b), VPArg(md_val)});
}

}  // namespace Internal
}  // namespace Halide
