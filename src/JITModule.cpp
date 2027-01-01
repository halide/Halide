#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <set>
#include <string>

#include "CodeGen_Internal.h"
#include "CodeGen_LLVM.h"
#include "Debug.h"
#include "IRPrinter.h"
#include "JITModule.h"
#include "LLVM_Headers.h"
#include "LLVM_Output.h"
#include "LLVM_Runtime_Linker.h"
#include "Pipeline.h"
#include "Util.h"
#include "WasmExecutor.h"

// Must be included after LLVM_Headers.h because <windows.h> defines macros
// (e.g. IMAGE_FILE_MACHINE_UNKNOWN) that conflict with llvm/BinaryFormat/COFF.h.
#ifdef _WIN32
#ifdef _MSC_VER
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#include <sys/mman.h>
#endif

namespace Halide {
namespace Internal {

using std::string;

// On 32-bit targets, LLVM JIT code may reference libgcc helper functions
// that dlsym can't always resolve (e.g. under QEMU, or when the host
// compiler inlined them). We provide wrappers and register them in a
// builtins map that getSymbolAddress consults as a fallback.

#if defined(__GNUC__) && defined(__i386__)
extern "C" unsigned long __udivdi3(unsigned long a, unsigned long b);

static const std::map<std::string, uint64_t> i386_builtins = {
    {"__udivdi3", (uintptr_t)&__udivdi3},
};
#endif

// On arm-32, LLVM generates calls to __sync_* libgcc functions for atomic
// operations. We provide wrappers using GCC's __sync_* builtins, guarded
// by the __GCC_HAVE_SYNC_COMPARE_AND_SWAP_N predefined macros.
#if defined(__arm__)

static void halide__sync_synchronize() {
    __sync_synchronize();
}

#ifdef __GCC_HAVE_SYNC_COMPARE_AND_SWAP_1
static uint8_t halide__sync_lock_test_and_set_1(volatile uint8_t *ptr, uint8_t val) {
    return __sync_lock_test_and_set(ptr, val);
}
#endif

#ifdef __GCC_HAVE_SYNC_COMPARE_AND_SWAP_4
static uint32_t halide__sync_fetch_and_add_4(volatile uint32_t *ptr, uint32_t val) {
    return __sync_fetch_and_add(ptr, val);
}
static uint32_t halide__sync_fetch_and_sub_4(volatile uint32_t *ptr, uint32_t val) {
    return __sync_fetch_and_sub(ptr, val);
}
static uint32_t halide__sync_fetch_and_or_4(volatile uint32_t *ptr, uint32_t val) {
    return __sync_fetch_and_or(ptr, val);
}
static uint32_t halide__sync_fetch_and_and_4(volatile uint32_t *ptr, uint32_t val) {
    return __sync_fetch_and_and(ptr, val);
}
static uint32_t halide__sync_val_compare_and_swap_4(volatile uint32_t *ptr, uint32_t oldval, uint32_t newval) {
    return __sync_val_compare_and_swap(ptr, oldval, newval);
}
#endif

#ifdef __GCC_HAVE_SYNC_COMPARE_AND_SWAP_8
static uint64_t halide__sync_fetch_and_add_8(volatile uint64_t *ptr, uint64_t val) {
    return __sync_fetch_and_add(ptr, val);
}
static uint64_t halide__sync_fetch_and_sub_8(volatile uint64_t *ptr, uint64_t val) {
    return __sync_fetch_and_sub(ptr, val);
}
static uint64_t halide__sync_val_compare_and_swap_8(volatile uint64_t *ptr, uint64_t oldval, uint64_t newval) {
    return __sync_val_compare_and_swap(ptr, oldval, newval);
}
#endif

static const std::map<std::string, uint64_t> arm32_sync_builtins = {
    {"__sync_synchronize", (uintptr_t)&halide__sync_synchronize},
#ifdef __GCC_HAVE_SYNC_COMPARE_AND_SWAP_1
    {"__sync_lock_test_and_set_1", (uintptr_t)&halide__sync_lock_test_and_set_1},
#endif
#ifdef __GCC_HAVE_SYNC_COMPARE_AND_SWAP_4
    {"__sync_fetch_and_add_4", (uintptr_t)&halide__sync_fetch_and_add_4},
    {"__sync_fetch_and_sub_4", (uintptr_t)&halide__sync_fetch_and_sub_4},
    {"__sync_fetch_and_or_4", (uintptr_t)&halide__sync_fetch_and_or_4},
    {"__sync_fetch_and_and_4", (uintptr_t)&halide__sync_fetch_and_and_4},
    {"__sync_val_compare_and_swap_4", (uintptr_t)&halide__sync_val_compare_and_swap_4},
#endif
#ifdef __GCC_HAVE_SYNC_COMPARE_AND_SWAP_8
    {"__sync_fetch_and_add_8", (uintptr_t)&halide__sync_fetch_and_add_8},
    {"__sync_fetch_and_sub_8", (uintptr_t)&halide__sync_fetch_and_sub_8},
    {"__sync_val_compare_and_swap_8", (uintptr_t)&halide__sync_val_compare_and_swap_8},
#endif
};

#endif  // defined(__arm__)

#ifdef _WIN32
void *get_symbol_address(const char *s) {
    return (void *)GetProcAddress(GetModuleHandle(nullptr), s);
}
#else
void *get_symbol_address(const char *s) {
    // Mac OS 10.11 fails to return a symbol address if nullptr or RTLD_DEFAULT
    // is passed to dlsym. This seems to work.
    void *handle = dlopen(nullptr, RTLD_LAZY);
    void *result = dlsym(handle, s);
    dlclose(handle);
    return result;
}
#endif

namespace {

bool have_symbol(const char *s) {
    return get_symbol_address(s) != nullptr;
}

typedef struct CUctx_st *CUcontext;

typedef struct cl_context_st *cl_context;
typedef struct cl_command_queue_st *cl_command_queue;

void load_metal() {
#if defined(__APPLE__)
    if (have_symbol("MTLCreateSystemDefaultDevice")) {
        debug(1) << "Metal framework already linked in...\n";
    } else {
        debug(1) << "Looking for Metal framework...\n";
        string error;
        llvm::sys::DynamicLibrary::LoadLibraryPermanently("/System/Library/Frameworks/Metal.framework/Metal", &error);
        user_assert(error.empty()) << "Could not find Metal.framework\n";
    }
#else
    internal_error << "JIT support for Metal only implemented on OS X\n";
#endif
}

void load_vulkan() {
    if (have_symbol("vkGetInstanceProcAddr")) {
        debug(1) << "Vulkan support code already linked in...\n";
    } else {
        debug(1) << "Looking for Vulkan support code...\n";

        const auto try_load = [](const char *libname) -> string {
            debug(1) << "Trying " << libname << "... ";
            string error;
            llvm::sys::DynamicLibrary::LoadLibraryPermanently(libname, &error);
            debug(1) << (error.empty() ? "found!\n" : "not found.\n");
            return error;
        };

        string error;

        auto env_libname = get_env_variable("HL_VK_LOADER_LIB");
        if (!env_libname.empty()) {
            error = try_load(env_libname.c_str());
        }

        // First, attempt to find the versioned library (per the Vulkan API docs), otherwise
        // fallback to unversioned libs, and known common paths
        if (!error.empty()) {
            const char *libnames[] = {
#if defined(__APPLE__)
                "libvulkan.1.dylib",
                "libvulkan.dylib",
                "/usr/local/lib/libvulkan.dylib",
                "libMoltenVK.dylib",
                "vulkan.framework/vulkan",
                "MoltenVK.framework/MoltenVK"
#elif defined(_WIN32)
                "vulkan-1.dll",
#else
                "libvulkan.so.1",
                "libvulkan.so",
#endif
            };

            for (const char *libname : libnames) {
                error = try_load(libname);
                if (error.empty()) {
                    break;
                }
            }
        }
        user_assert(error.empty()) << "Could not find a Vulkan loader library: " << error << "\n"
                                   << "(Try setting the env var HL_VK_LOADER_LIB to an explicit path to fix this.)\n";
    }
}

void load_webgpu() {
    debug(1) << "Looking for a native WebGPU implementation...\n";

    const auto try_load = [](const char *libname) -> string {
        debug(1) << "Trying " << libname << "... ";
        string error;
        llvm::sys::DynamicLibrary::LoadLibraryPermanently(libname, &error);
        debug(1) << (error.empty() ? "found!\n" : "not found.\n");
        return error;
    };

    string error;

    auto env_libname = get_env_variable("HL_WEBGPU_NATIVE_LIB");
    if (!env_libname.empty()) {
        error = try_load(env_libname.c_str());
    }
    if (env_libname.empty() || !error.empty()) {
        const char *libnames[] = {
            // Dawn (Chromium).
            "libwebgpu_dawn.so",
            "libwebgpu_dawn.dylib",
            "webgpu_dawn.dll",

            // wgpu (Firefox).
            "libwgpu.so",
            "libwgpu.dylib",
            "wgpu.dll",
        };

        for (const char *libname : libnames) {
            error = try_load(libname);
            if (error.empty()) {
                break;
            }
        }
    }
    user_assert(error.empty()) << "Could not find a native WebGPU library: " << error << "\n"
                               << "(Try setting the env var HL_WEBGPU_NATIVE_LIB to an explicit path to fix this.)\n";
}

}  // namespace

using namespace llvm;

class JITModuleContents {
public:
    mutable RefCount ref_count;

    // Just construct a module with symbols to import into other modules.
    JITModuleContents() = default;

    ~JITModuleContents() {
        if (JIT != nullptr) {
            auto err = dtorRunner->run();
            internal_assert(!err) << llvm::toString(std::move(err)) << "\n";
        }
    }

    std::map<std::string, JITModule::Symbol> exports;
    std::unique_ptr<llvm::LLVMContext> context = std::make_unique<llvm::LLVMContext>();
    std::unique_ptr<llvm::orc::LLJIT> JIT = nullptr;
    std::unique_ptr<llvm::orc::CtorDtorRunner> dtorRunner = nullptr;
    std::vector<JITModule> dependencies;
    JITModule::Symbol entrypoint;
    JITModule::Symbol argv_entrypoint;

    std::string name;
};

template<>
RefCount &ref_count<JITModuleContents>(const JITModuleContents *f) noexcept {
    return f->ref_count;
}

template<>
void destroy<JITModuleContents>(const JITModuleContents *f) {
    delete f;
}

namespace {

// Retrieve a function pointer from an llvm module, possibly by compiling it.
JITModule::Symbol compile_and_get_function(llvm::orc::LLJIT &JIT, const string &name) {
    debug(2) << "JIT Compiling " << name << "\n";

    auto addr = JIT.lookup(name);
    internal_assert(addr) << llvm::toString(addr.takeError()) << "\n";

    void *f = (void *)addr->toPtr<void()>();
    if (!f) {
        internal_error << "Compiling " << name << " returned nullptr\n";
    }

    JITModule::Symbol symbol(f);

    debug(2) << "Function " << name << " is at " << f << "\n";

    return symbol;
}

// Expand LLVM's search for symbols to include code contained in a set of JITModule.
class HalideJITMemoryManager : public SectionMemoryManager {
    std::vector<JITModule> modules;

public:
    HalideJITMemoryManager(const std::vector<JITModule> &modules)
        : modules(modules) {
    }

    uint64_t getSymbolAddress(const std::string &name) override {
        for (const auto &module : modules) {
            std::map<std::string, JITModule::Symbol>::const_iterator iter = module.exports().find(name);
            if (iter == module.exports().end() && starts_with(name, "_")) {
                iter = module.exports().find(name.substr(1));
            }
            if (iter != module.exports().end()) {
                return llvm::orc::ExecutorAddr::fromPtr(iter->second.address).getValue();
            }
        }
        uint64_t result = SectionMemoryManager::getSymbolAddress(name);
        internal_assert(result != 0)
            << "HalideJITMemoryManager: unable to find address for " << name << "\n";
        return result;
    }

    // We don't support throwing C++ exceptions through JIT-compiled code. Avoid
    // any issues with it by just opting out.
    void registerEHFrames(uint8_t *, uint64_t, size_t) override {};
    void deregisterEHFrames() override {};
};

}  // namespace

JITModule::JITModule() {
    jit_module = new JITModuleContents();
}

namespace {

// Debug info of JIT-compiled code points into a .stmt file in the temp
// directory, named after its contents so that recompiling the same pipeline
// reuses it.
std::string write_jit_stmt_file(const std::string &module_name, const std::string &text, const std::string &extension) {
    llvm::MD5 md5;
    md5.update(text);
    llvm::MD5::MD5Result digest = md5.final();
    llvm::SmallString<32> checksum;
    llvm::MD5::stringifyResult(digest, checksum);

    llvm::SmallString<256> path;
    llvm::sys::path::system_temp_directory(/* ErasedOnReboot */ true, path);
    llvm::sys::path::append(path, "halide-jit-" + module_name + "-" + checksum.str().substr(0, 16).str() + extension);
    if (!llvm::sys::fs::exists(path)) {
        std::error_code error;
        llvm::raw_fd_ostream out(path, error);
        if (error) {
            debug(1) << "Could not write " << path.str().str() << ": " << error.message() << "\n";
        } else {
            out << text;
        }
    }
    debug(1) << "Debug info of JIT module " << module_name << " refers to " << path.str().str() << "\n";
    return path.str().str();
}

}  // namespace

JITModule::JITModule(const Module &m, const LoweredFunc &fn,
                     const std::vector<JITModule> &dependencies) {
    jit_module = new JITModuleContents();
    std::optional<StmtSourceMap> debug_source;
    if (m.target().has_feature(Target::DebugSymbols)) {
        debug_source = print_with_source_map(m);
        debug_source->path = write_jit_stmt_file(m.name(), debug_source->text, ".stmt");
    } else if (m.target().has_feature(Target::DebugSymbolsConceptual)) {
        debug_source = print_with_source_map(m.get_conceptual_stmt());
        debug_source->path = write_jit_stmt_file(m.name(), debug_source->text, ".conceptual.stmt");
    }
    std::unique_ptr<llvm::Module> llvm_module(
        compile_module_to_llvm_module(m, *jit_module->context, debug_source ? &*debug_source : nullptr));
    std::vector<JITModule> deps_with_runtime = dependencies;
    std::vector<JITModule> shared_runtime = JITSharedRuntime::get(llvm_module.get(), m.target());
    deps_with_runtime.insert(deps_with_runtime.end(), shared_runtime.begin(), shared_runtime.end());
    compile_module(std::move(llvm_module), fn.name, m.target(), deps_with_runtime);
    // If -time-passes is in HL_LLVM_ARGS, this will print llvm pass time
    // statistics. Otherwise it's a no-op.
    llvm::reportAndResetTimings();
}

namespace {
void compile_module_impl(
    IntrusivePtr<JITModuleContents> &jit_module,
    std::unique_ptr<llvm::Module> m, const string &function_name, const Target &target,
    const std::vector<JITModule> &dependencies,
    const std::vector<std::string> &requested_exports) {

    // Ensure that LLVM is initialized
    CodeGen_LLVM::initialize_llvm();
#if LLVM_VERSION >= 240
    m->getContext().setLibraryOptions(get_llvm_library_options());
#endif

    if (!WasmModule::can_jit_target(target)) {
        auto pac_abi = [](const Target &x) {
            return x.has_feature(Target::ARM64eX1) ? 2 : (x.has_feature(Target::ARM64e) ? 1 : 0);
        };
        const Target host = get_host_target();
        user_assert(pac_abi(target) == pac_abi(host))
            << "Cannot JIT target (" << target << ") with a different arm64e pointer authentication ABI than the host (" << host << ").\n";
    }

    // Make the execution engine
    debug(2) << "Creating new execution engine\n";
    debug(2) << "Target triple: " << m->getTargetTriple().str() << "\n";
    string error_string;

    llvm::for_each(*m, set_function_attributes_from_halide_target_options);
    apply_arm64e_pointer_authentication(*m, target);
    workaround_aarch64_sve_bitcast_i1_extract(*m, target);

    llvm::TargetOptions options;
    get_target_options(*m, options);

    DataLayout initial_module_data_layout = m->getDataLayout();
    string module_name = m->getModuleIdentifier();

    // Build TargetMachine
    llvm::orc::JITTargetMachineBuilder tm_builder(llvm::Triple(m->getTargetTriple()));
    tm_builder.setOptions(options);
    tm_builder.setCodeGenOptLevel(CodeGenOptLevel::Aggressive);
    if (target.arch == Target::Arch::RISCV) {
        tm_builder.setCodeModel(llvm::CodeModel::Medium);
    }

    auto tm = tm_builder.createTargetMachine();
    internal_assert(tm) << llvm::toString(tm.takeError()) << "\n";

    DataLayout target_data_layout(tm.get()->createDataLayout());
    if (initial_module_data_layout != target_data_layout) {
        internal_error << "Warning: data layout mismatch between module ("
                       << initial_module_data_layout.getStringRepresentation()
                       << ") and what the execution engine expects ("
                       << target_data_layout.getStringRepresentation() << ")\n";
    }

    // Create LLJIT
    const auto compilerBuilder = [&](const llvm::orc::JITTargetMachineBuilder & /*jtmb*/)
        -> llvm::Expected<std::unique_ptr<llvm::orc::IRCompileLayer::IRCompiler>> {
        return std::make_unique<llvm::orc::TMOwningSimpleCompiler>(std::move(*tm));
    };

    llvm::orc::LLJITBuilderState::ObjectLinkingLayerCreator linkerBuilder;
    if ((target.arch == Target::Arch::X86 && target.bits == 32) ||
        (target.arch == Target::Arch::ARM && target.bits == 32) ||
        target.os == Target::Windows) {
        // Fallback to RTDyld-based linking to workaround errors:
        // i386: "JIT session error: Unsupported i386 relocation:4" (R_386_PLT32)
        // ARM 32bit: Unsupported target machine architecture in ELF object shared runtime-jitted-objectbuffer
        // Windows 64-bit: JIT session error: could not register eh-frame: __register_frame function not found
        linkerBuilder = [&](llvm::orc::ExecutionSession &session
#if LLVM_VERSION >= 230
                            ,
                            llvm::jitlink::JITLinkMemoryManager &
#endif
                        ) {
            auto layer = std::make_unique<llvm::orc::RTDyldObjectLinkingLayer>(session, [&](const llvm::MemoryBuffer &) {
                return std::make_unique<HalideJITMemoryManager>(dependencies);
            });
            if (target.has_feature(Target::DebugSymbols) || target.has_feature(Target::DebugSymbolsConceptual)) {
                layer->registerJITEventListener(*llvm::JITEventListener::createGDBRegistrationListener());
            }
            return layer;
        };
    } else {
        linkerBuilder = [](llvm::orc::ExecutionSession &session
#if LLVM_VERSION >= 230
                           ,
                           llvm::jitlink::JITLinkMemoryManager &memMgr
#endif
                        ) {
#if LLVM_VERSION >= 230
            return std::make_unique<llvm::orc::ObjectLinkingLayer>(session, memMgr);
#else
            return std::make_unique<llvm::orc::ObjectLinkingLayer>(session);
#endif
        };
    }

    auto JIT = llvm::cantFail(llvm::orc::LLJITBuilder()
                                  .setDataLayout(target_data_layout)
                                  .setCompileFunctionCreator(compilerBuilder)
                                  .setObjectLinkingLayerCreator(linkerBuilder)
                                  .create());

    if ((target.has_feature(Target::DebugSymbols) || target.has_feature(Target::DebugSymbolsConceptual)) &&
        llvm::isa<llvm::orc::ObjectLinkingLayer>(JIT->getObjLinkingLayer())) {
        // Tell debuggers about the code, through the GDB JIT interface. The
        // function that registers it with the debugger is looked up among the
        // symbols of the process, which do not include it when LLVM is linked
        // statically, so define it there. It is also exported from libHalide
        // (see exported_symbols.ldscript/.osx) for lookups that go through
        // dlsym.
        if (llvm::orc::JITDylibSP process = JIT->getProcessSymbolsJITDylib()) {
            llvm::orc::SymbolMap symbols;
            symbols[JIT->mangleAndIntern("llvm_orc_registerJITLoaderGDBAllocAction")] =
                llvm::orc::ExecutorSymbolDef(llvm::orc::ExecutorAddr::fromPtr(&llvm_orc_registerJITLoaderGDBAllocAction),
                                             llvm::JITSymbolFlags::Exported);
            if (llvm::Error error = process->define(llvm::orc::absoluteSymbols(std::move(symbols)))) {
                debug(1) << "Could not define the debugger registration function for JIT code: "
                         << llvm::toString(std::move(error)) << "\n";
            }
        }
        if (llvm::Error error = llvm::orc::enableDebuggerSupport(*JIT)) {
            debug(1) << "Could not enable debugger support for JIT code: "
                     << llvm::toString(std::move(error)) << "\n";
        }
    }

    auto ctors = llvm::orc::getConstructors(*m);
    llvm::orc::CtorDtorRunner ctorRunner(JIT->getMainJITDylib());
    ctorRunner.add(ctors);

    auto dtors = llvm::orc::getDestructors(*m);
    auto dtorRunner = std::make_unique<llvm::orc::CtorDtorRunner>(JIT->getMainJITDylib());
    dtorRunner->add(dtors);

#ifdef _WIN32
    // JIT code has no import table, so the process-wide search below can bind
    // C runtime functions to any loaded CRT that exports them, e.g. the
    // msvcrt.dll that advapi32.dll pulls in. Each CRT has its own state (the
    // environment, FILE handles, the heap), so search the CRT that libHalide
    // itself uses first.
    const void *crt_function = (const void *)&::getenv;
    HMODULE crt = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)crt_function, &crt)) {
        JIT->getMainJITDylib().addGenerator(
            std::make_unique<llvm::orc::DynamicLibrarySearchGenerator>(
                llvm::sys::DynamicLibrary(crt), target_data_layout.getGlobalPrefix()));
    }
#endif

    // Resolve system symbols (like pthread, dl and others)
#if defined(__GNUC__) && !defined(__clang__)
    // GCC's -Wuninitialized/-Wmaybe-uninitialized misfires on the move
    // constructor of the default-constructed llvm::unique_function
    // (AddAbsoluteSymbolsFn) that GetForCurrentProcess() takes by default
    // argument, after LLVM's unique_function was refactored upstream
    // (llvm/llvm-project#208251). Which of the two warnings fires depends
    // on the GCC version, so both are silenced here.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wuninitialized"
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#endif
    auto gen = llvm::orc::DynamicLibrarySearchGenerator::GetForCurrentProcess(target_data_layout.getGlobalPrefix());
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif
    internal_assert(gen) << llvm::toString(gen.takeError()) << "\n";
    JIT->getMainJITDylib().addGenerator(std::move(gen.get()));

    llvm::orc::ThreadSafeModule tsm(std::move(m), std::move(jit_module->context));
    auto err = JIT->addIRModule(std::move(tsm));
    internal_assert(!err) << llvm::toString(std::move(err)) << "\n";

    // Resolve symbol dependencies
    llvm::orc::SymbolMap newSymbols;
    auto symbolStringPool = JIT->getExecutionSession().getExecutorProcessControl().getSymbolStringPool();
    for (const auto &module : dependencies) {
        for (auto const &iter : module.exports()) {
            orc::SymbolStringPtr name = symbolStringPool->intern(iter.first);
            orc::SymbolStringPtr _name = symbolStringPool->intern("_" + iter.first);
            auto symbol = llvm::orc::ExecutorAddr::fromPtr(iter.second.address);
            if (!newSymbols.count(name)) {
                newSymbols.insert({name, {symbol, JITSymbolFlags::Exported}});
            }
            if (!newSymbols.count(_name)) {
                newSymbols.insert({_name, {symbol, JITSymbolFlags::Exported}});
            }
        }
    }

    // On 32-bit targets, add libgcc builtins that dlsym can't find.
#if defined(__GNUC__) && defined(__i386__)
    for (const auto &[sym_name, sym_addr] : i386_builtins) {
        auto name = symbolStringPool->intern(sym_name);
        if (!newSymbols.count(name)) {
            newSymbols.insert({name, {llvm::orc::ExecutorAddr(sym_addr), JITSymbolFlags::Exported}});
        }
    }
#endif
#if defined(__arm__)
    for (const auto &[sym_name, sym_addr] : arm32_sync_builtins) {
        auto name = symbolStringPool->intern(sym_name);
        if (!newSymbols.count(name)) {
            newSymbols.insert({name, {llvm::orc::ExecutorAddr(sym_addr), JITSymbolFlags::Exported}});
        }
    }
#endif

    err = JIT->getMainJITDylib().define(orc::absoluteSymbols(std::move(newSymbols)));
    internal_assert(!err) << llvm::toString(std::move(err)) << "\n";

    // Retrieve function pointers from the compiled module (which also
    // triggers compilation)
    debug(1) << "JIT compiling " << module_name
             << " for " << target.to_string() << "\n";

    using Symbol = JITModule::Symbol;
    std::map<std::string, Symbol> exports;

    Symbol entrypoint;
    Symbol argv_entrypoint;
    if (!function_name.empty()) {
        entrypoint = compile_and_get_function(*JIT, function_name);
        exports[function_name] = entrypoint;
        argv_entrypoint = compile_and_get_function(*JIT, function_name + "_argv");
        exports[function_name + "_argv"] = argv_entrypoint;
    }

    for (const auto &requested_export : requested_exports) {
        exports[requested_export] = compile_and_get_function(*JIT, requested_export);
    }

    err = ctorRunner.run();
    internal_assert(!err) << llvm::toString(std::move(err)) << "\n";

    // Stash the various objects that need to stay alive behind a reference-counted pointer.
    jit_module->exports = exports;
    jit_module->JIT = std::move(JIT);
    jit_module->dtorRunner = std::move(dtorRunner);
    jit_module->dependencies = dependencies;
    jit_module->entrypoint = entrypoint;
    jit_module->argv_entrypoint = argv_entrypoint;
    jit_module->name = function_name;
}
}  // namespace

void JITModule::compile_module(std::unique_ptr<llvm::Module> m, const string &function_name, const Target &target,
                               const std::vector<JITModule> &dependencies,
                               const std::vector<std::string> &requested_exports) {
    // LLJIT's SimpleCompiler triggers LLVM's AsmPrinter, which can use a large
    // amount of stack (observed stack overflows on macOS worker threads with
    // 512KB default stacks). Use run_with_large_stack to ensure enough space.
    run_with_large_stack([&]() {
        compile_module_impl(jit_module, std::move(m), function_name, target, dependencies, requested_exports);
    });
}

/*static*/
JITModule JITModule::make_trampolines_module(const Target &target_arg,
                                             const std::map<std::string, JITExtern> &externs,
                                             const std::string &suffix,
                                             const std::vector<JITModule> &deps) {
    Target target = target_arg;
    target.set_feature(Target::JIT);

    JITModule result;
    std::vector<std::pair<std::string, ExternSignature>> extern_signatures;
    std::vector<std::string> requested_exports;
    for (const std::pair<const std::string, JITExtern> &e : externs) {
        const std::string &callee_name = e.first;
        const std::string wrapper_name = callee_name + suffix;
        const ExternCFunction &extern_c = e.second.extern_c_function();
        result.add_extern_for_export(callee_name, extern_c);
        requested_exports.push_back(wrapper_name);
        extern_signatures.emplace_back(callee_name, extern_c.signature());
    }

    std::unique_ptr<llvm::Module> llvm_module = CodeGen_LLVM::compile_trampolines(
        target, *result.jit_module->context, suffix, extern_signatures);

    result.compile_module(std::move(llvm_module), /*function_name*/ "", target, deps, requested_exports);

    return result;
}

const std::map<std::string, JITModule::Symbol> &JITModule::exports() const {
    return jit_module->exports;
}

JITModule::Symbol JITModule::find_symbol_by_name(const std::string &name) const {
    std::map<std::string, JITModule::Symbol>::iterator it = jit_module->exports.find(name);
    if (it != jit_module->exports.end()) {
        return it->second;
    }
    for (const JITModule &dep : jit_module->dependencies) {
        JITModule::Symbol s = dep.find_symbol_by_name(name);
        if (s.address) {
            return s;
        }
    }
    return JITModule::Symbol();
}

void *JITModule::main_function() const {
    return jit_module->entrypoint.address;
}

JITModule::Symbol JITModule::entrypoint_symbol() const {
    return jit_module->entrypoint;
}

int (*JITModule::argv_function() const)(const void *const *) {
    return (int (*)(const void *const *))jit_module->argv_entrypoint.address;
}

JITModule::Symbol JITModule::argv_entrypoint_symbol() const {
    return jit_module->argv_entrypoint;
}

namespace {

bool module_already_in_graph(const JITModuleContents *start, const JITModuleContents *target, std::set<const JITModuleContents *> &already_seen) {
    if (start == target) {
        return true;
    }
    if (already_seen.count(start) != 0) {
        return false;
    }
    already_seen.insert(start);
    for (const JITModule &dep_holder : start->dependencies) {
        const JITModuleContents *dep = dep_holder.jit_module.get();
        if (module_already_in_graph(dep, target, already_seen)) {
            return true;
        }
    }
    return false;
}

}  // namespace

void JITModule::add_dependency(JITModule &dep) {
    std::set<const JITModuleContents *> already_seen;
    internal_assert(!module_already_in_graph(dep.jit_module.get(), jit_module.get(), already_seen)) << "JITModule::add_dependency: creating circular dependency graph.\n";
    jit_module->dependencies.push_back(dep);
}

void JITModule::add_symbol_for_export(const std::string &name, const Symbol &extern_symbol) {
    jit_module->exports[name] = extern_symbol;
}

void JITModule::add_extern_for_export(const std::string &name,
                                      const ExternCFunction &extern_c_function) {
    Symbol symbol(extern_c_function.address());
    jit_module->exports[name] = symbol;
}

void JITModule::memoization_cache_set_size(int64_t size) const {
    std::map<std::string, Symbol>::const_iterator f =
        exports().find("halide_memoization_cache_set_size");
    if (f != exports().end()) {
        (reinterpret_bits<void (*)(int64_t)>(f->second.address))(size);
    }
}

void JITModule::memoization_cache_evict(uint64_t eviction_key) const {
    std::map<std::string, Symbol>::const_iterator f =
        exports().find("halide_memoization_cache_evict");
    if (f != exports().end()) {
        (reinterpret_bits<void (*)(void *, uint64_t)>(f->second.address))(nullptr, eviction_key);
    }
}

void JITModule::reuse_device_allocations(bool b) const {
    std::map<std::string, Symbol>::const_iterator f =
        exports().find("halide_reuse_device_allocations");
    if (f != exports().end()) {
        (reinterpret_bits<int (*)(void *, bool)>(f->second.address))(nullptr, b);
    }
}

void JITModule::set_trace_file(int fd) const {
    std::map<std::string, Symbol>::const_iterator f =
        exports().find("halide_set_trace_file");
    if (f != exports().end()) {
        (reinterpret_bits<void (*)(void *, int)>(f->second.address))(nullptr, fd);
    }
}

int JITModule::get_num_threads() const {
    std::map<std::string, Symbol>::const_iterator f =
        exports().find("halide_get_num_threads");
    if (f != exports().end()) {
        return (reinterpret_bits<int (*)()>(f->second.address))();
    }
    return 1;
}

int JITModule::set_num_threads(int n) const {
    std::map<std::string, Symbol>::const_iterator f =
        exports().find("halide_set_num_threads");
    if (f != exports().end()) {
        return (reinterpret_bits<int (*)(int)>(f->second.address))(n);
    }
    return 1;
}

int JITModule::thread_pool_keep_awake(bool keep_awake) const {
    std::map<std::string, Symbol>::const_iterator f =
        exports().find("halide_thread_pool_keep_awake");
    if (f != exports().end()) {
        return (reinterpret_bits<int (*)(bool)>(f->second.address))(keep_awake);
    }
    return 0;
}

bool JITModule::compiled() const {
    return jit_module->JIT != nullptr;
}

namespace {

JITHandlers runtime_internal_handlers;
JITHandlers default_handlers;
JITHandlers active_handlers;
int64_t default_cache_size;
int default_trace_file = -1;

// The number of references held through JITSharedRuntime::thread_pool_keep_awake,
// and whether the MainShared runtime currently holds one reference on their
// behalf. Guarded by shared_runtimes_mutex.
int keep_awake_count = 0;
bool keep_awake_applied = false;

void merge_handlers(JITHandlers &base, const JITHandlers &addins) {
    if (addins.custom_print) {
        base.custom_print = addins.custom_print;
    }
    if (addins.custom_malloc) {
        base.custom_malloc = addins.custom_malloc;
    }
    if (addins.custom_free) {
        base.custom_free = addins.custom_free;
    }
    if (addins.custom_do_task) {
        base.custom_do_task = addins.custom_do_task;
    }
    if (addins.custom_do_par_for) {
        base.custom_do_par_for = addins.custom_do_par_for;
    }
    if (addins.custom_error) {
        base.custom_error = addins.custom_error;
    }
    if (addins.custom_trace) {
        base.custom_trace = addins.custom_trace;
    }
    if (addins.custom_get_symbol) {
        base.custom_get_symbol = addins.custom_get_symbol;
    }
    if (addins.custom_load_library) {
        base.custom_load_library = addins.custom_load_library;
    }
    if (addins.custom_get_library_symbol) {
        base.custom_get_library_symbol = addins.custom_get_library_symbol;
    }
    if (addins.custom_cuda_acquire_context) {
        base.custom_cuda_acquire_context = addins.custom_cuda_acquire_context;
    }
    if (addins.custom_cuda_release_context) {
        base.custom_cuda_release_context = addins.custom_cuda_release_context;
    }
    if (addins.custom_cuda_get_stream) {
        base.custom_cuda_get_stream = addins.custom_cuda_get_stream;
    }
    if (addins.custom_opencl_acquire_context) {
        base.custom_opencl_acquire_context = addins.custom_opencl_acquire_context;
    }
    if (addins.custom_opencl_release_context) {
        base.custom_opencl_release_context = addins.custom_opencl_release_context;
    }
    if (addins.custom_metal_acquire_context) {
        base.custom_metal_acquire_context = addins.custom_metal_acquire_context;
    }
    if (addins.custom_metal_release_context) {
        base.custom_metal_release_context = addins.custom_metal_release_context;
    }
    if (addins.custom_d3d12compute_acquire_context) {
        base.custom_d3d12compute_acquire_context = addins.custom_d3d12compute_acquire_context;
    }
    if (addins.custom_d3d12compute_release_context) {
        base.custom_d3d12compute_release_context = addins.custom_d3d12compute_release_context;
    }
    if (addins.custom_vulkan_acquire_context) {
        base.custom_vulkan_acquire_context = addins.custom_vulkan_acquire_context;
    }
    if (addins.custom_vulkan_release_context) {
        base.custom_vulkan_release_context = addins.custom_vulkan_release_context;
    }
    if (addins.custom_webgpu_acquire_context) {
        base.custom_webgpu_acquire_context = addins.custom_webgpu_acquire_context;
    }
    if (addins.custom_webgpu_release_context) {
        base.custom_webgpu_release_context = addins.custom_webgpu_release_context;
    }
}

void print_handler(JITUserContext *context, const char *msg) {
    if (context && context->handlers.custom_print) {
        context->handlers.custom_print(context, msg);
    } else {
        active_handlers.custom_print(context, msg);
    }
}

void *malloc_handler(JITUserContext *context, size_t x) {
    if (context && context->handlers.custom_malloc) {
        return context->handlers.custom_malloc(context, x);
    } else {
        return active_handlers.custom_malloc(context, x);
    }
}

void free_handler(JITUserContext *context, void *ptr) {
    if (context && context->handlers.custom_free) {
        context->handlers.custom_free(context, ptr);
    } else {
        active_handlers.custom_free(context, ptr);
    }
}

int do_task_handler(JITUserContext *context, int (*f)(JITUserContext *, int, uint8_t *), int idx,
                    uint8_t *closure) {
    if (context && context->handlers.custom_do_task) {
        return context->handlers.custom_do_task(context, f, idx, closure);
    } else {
        return active_handlers.custom_do_task(context, f, idx, closure);
    }
}

int do_par_for_handler(JITUserContext *context, int (*f)(JITUserContext *, int, uint8_t *),
                       int min, int size, uint8_t *closure) {
    if (context && context->handlers.custom_do_par_for) {
        return context->handlers.custom_do_par_for(context, f, min, size, closure);
    } else {
        return active_handlers.custom_do_par_for(context, f, min, size, closure);
    }
}

void error_handler_handler(JITUserContext *context, const char *msg) {
    if (context && context->handlers.custom_error) {
        context->handlers.custom_error(context, msg);
    } else {
        active_handlers.custom_error(context, msg);
    }
}

int32_t trace_handler(JITUserContext *context, const halide_trace_event_t *e) {
    if (context && context->handlers.custom_trace) {
        return context->handlers.custom_trace(context, e);
    } else {
        return active_handlers.custom_trace(context, e);
    }
}

void *get_symbol_handler(const char *name) {
    return (*active_handlers.custom_get_symbol)(name);
}

void *load_library_handler(const char *name) {
    return (*active_handlers.custom_load_library)(name);
}

void *get_library_symbol_handler(void *lib, const char *name) {
    return (*active_handlers.custom_get_library_symbol)(lib, name);
}

int cuda_acquire_context_handler(JITUserContext *context, void **cuda_context_ptr, bool create) {
    if (context && context->handlers.custom_cuda_acquire_context) {
        return context->handlers.custom_cuda_acquire_context(context, cuda_context_ptr, create);
    } else {
        return active_handlers.custom_cuda_acquire_context(context, cuda_context_ptr, create);
    }
}

int cuda_release_context_handler(JITUserContext *context) {
    if (context && context->handlers.custom_cuda_release_context) {
        return context->handlers.custom_cuda_release_context(context);
    } else {
        return active_handlers.custom_cuda_release_context(context);
    }
}

int cuda_get_stream_handler(JITUserContext *context, void *cuda_context, void **cuda_stream_ptr) {
    if (context && context->handlers.custom_cuda_get_stream) {
        return context->handlers.custom_cuda_get_stream(context, cuda_context, cuda_stream_ptr);
    } else {
        return active_handlers.custom_cuda_get_stream(context, cuda_context, cuda_stream_ptr);
    }
}

int opencl_acquire_context_handler(JITUserContext *context, void **cl_context_ptr, void **cl_command_queue_ptr, bool create) {
    if (context && context->handlers.custom_opencl_acquire_context) {
        return context->handlers.custom_opencl_acquire_context(context, cl_context_ptr, cl_command_queue_ptr, create);
    } else {
        return active_handlers.custom_opencl_acquire_context(context, cl_context_ptr, cl_command_queue_ptr, create);
    }
}

int opencl_release_context_handler(JITUserContext *context) {
    if (context && context->handlers.custom_opencl_release_context) {
        return context->handlers.custom_opencl_release_context(context);
    } else {
        return active_handlers.custom_opencl_release_context(context);
    }
}

int metal_acquire_context_handler(JITUserContext *context, void **metal_device_ptr, void **metal_command_queue_ptr, bool create) {
    if (context && context->handlers.custom_metal_acquire_context) {
        return context->handlers.custom_metal_acquire_context(context, metal_device_ptr, metal_command_queue_ptr, create);
    } else {
        return active_handlers.custom_metal_acquire_context(context, metal_device_ptr, metal_command_queue_ptr, create);
    }
}

int metal_release_context_handler(JITUserContext *context) {
    if (context && context->handlers.custom_metal_release_context) {
        return context->handlers.custom_metal_release_context(context);
    } else {
        return active_handlers.custom_metal_release_context(context);
    }
}

int d3d12compute_acquire_context_handler(JITUserContext *context, void **d3d12_device_ptr, void **d3d12_command_queue_ptr, bool create) {
    if (context && context->handlers.custom_d3d12compute_acquire_context) {
        return context->handlers.custom_d3d12compute_acquire_context(context, d3d12_device_ptr, d3d12_command_queue_ptr, create);
    } else {
        return active_handlers.custom_d3d12compute_acquire_context(context, d3d12_device_ptr, d3d12_command_queue_ptr, create);
    }
}

int d3d12compute_release_context_handler(JITUserContext *context) {
    if (context && context->handlers.custom_d3d12compute_release_context) {
        return context->handlers.custom_d3d12compute_release_context(context);
    } else {
        return active_handlers.custom_d3d12compute_release_context(context);
    }
}

int vulkan_acquire_context_handler(JITUserContext *context, void **allocator_ptr, void **instance_ptr, void **device_ptr,
                                   void **physical_device_ptr, void **queue_ptr, uint32_t *queue_family_index_ptr,
                                   void **messenger_ptr, bool create) {
    if (context && context->handlers.custom_vulkan_acquire_context) {
        return context->handlers.custom_vulkan_acquire_context(context, allocator_ptr, instance_ptr, device_ptr,
                                                               physical_device_ptr, queue_ptr, queue_family_index_ptr,
                                                               messenger_ptr, create);
    } else {
        return active_handlers.custom_vulkan_acquire_context(context, allocator_ptr, instance_ptr, device_ptr,
                                                             physical_device_ptr, queue_ptr, queue_family_index_ptr,
                                                             messenger_ptr, create);
    }
}

int vulkan_release_context_handler(JITUserContext *context, void *instance, void *device, void *queue, uint64_t messenger) {
    if (context && context->handlers.custom_vulkan_release_context) {
        return context->handlers.custom_vulkan_release_context(context, instance, device, queue, messenger);
    } else {
        return active_handlers.custom_vulkan_release_context(context, instance, device, queue, messenger);
    }
}

int webgpu_acquire_context_handler(JITUserContext *context, void **instance_ptr, void **adapter_ptr,
                                   void **device_ptr, void **staging_buffer_ptr, bool create) {
    if (context && context->handlers.custom_webgpu_acquire_context) {
        return context->handlers.custom_webgpu_acquire_context(context, instance_ptr, adapter_ptr, device_ptr, staging_buffer_ptr, create);
    } else {
        return active_handlers.custom_webgpu_acquire_context(context, instance_ptr, adapter_ptr, device_ptr, staging_buffer_ptr, create);
    }
}

int webgpu_release_context_handler(JITUserContext *context) {
    if (context && context->handlers.custom_webgpu_release_context) {
        return context->handlers.custom_webgpu_release_context(context);
    } else {
        return active_handlers.custom_webgpu_release_context(context);
    }
}

template<typename function_t>
function_t hook_function(const std::map<std::string, JITModule::Symbol> &exports, const char *hook_name, function_t hook) {
    auto iter = exports.find(hook_name);
    internal_assert(iter != exports.end()) << "Failed to find function " << hook_name << "\n";
    function_t (*hook_setter)(function_t) =
        reinterpret_bits<function_t (*)(function_t)>(iter->second.address);
    return (*hook_setter)(hook);
}

void adjust_module_ref_count(void *arg, int32_t count) {
    JITModuleContents *module = (JITModuleContents *)arg;

    debug(2) << "Adjusting refcount for module " << module->name << " by " << count << "\n";

    if (count > 0) {
        module->ref_count.increment();
    } else {
        module->ref_count.decrement();
    }
}

std::mutex shared_runtimes_mutex;

// The Halide runtime is broken up into pieces so that state can be
// shared across JIT compilations that do not use the same target
// options. At present, the split is into a MainShared module that
// contains most of the runtime except for device API specific code
// (GPU runtimes). There is one shared runtime per device API and a
// the JITModule for a Func depends on all device API modules
// specified in the target when it is JITted. (Instruction set variant
// specific code, such as math routines, is inlined into the module
// produced by compiling a Func so it can be specialized exactly for
// each target.)
enum RuntimeKind {
    MainShared,
    OpenCL,
    Metal,
    CUDA,
    Hexagon,
    D3D12Compute,
    Vulkan,
    WebGPU,
    OpenCLDebug,
    MetalDebug,
    CUDADebug,
    HexagonDebug,
    D3D12ComputeDebug,
    VulkanDebug,
    WebGPUDebug,
    MaxRuntimeKind
};

JITModule &shared_runtimes(RuntimeKind k) {
    // We're already guarded by the shared_runtimes_mutex
    static JITModule *m = nullptr;
    if (!m) {
        // Note that this is never freed. On windows this would invoke
        // static destructors that use threading objects, and these
        // don't work (crash or deadlock) after main exits.
        m = new JITModule[MaxRuntimeKind];
    }
    return m[k];
}

JITModule &make_module(llvm::Module *for_module, Target target,
                       RuntimeKind runtime_kind, const std::vector<JITModule> &deps,
                       bool create) {

    JITModule &runtime = shared_runtimes(runtime_kind);
    if (!runtime.compiled() && create) {
        // Ensure that JIT feature is set on target as it must be in
        // order for the right runtime components to be added.
        target.set_feature(Target::JIT);
        // msan doesn't work for jit modules
        target.set_feature(Target::MSAN, false);

        Target one_gpu(target);
        one_gpu.set_feature(Target::Debug, false);
        one_gpu.set_feature(Target::OpenCL, false);
        one_gpu.set_feature(Target::Metal, false);
        one_gpu.set_feature(Target::CUDA, false);
        one_gpu.set_feature(Target::HVX, false);
        one_gpu.set_feature(Target::D3D12Compute, false);
        one_gpu.set_feature(Target::Vulkan, false);
        one_gpu.set_feature(Target::WebGPU, false);
        string module_name;
        switch (runtime_kind) {
        case OpenCLDebug:
            one_gpu.set_feature(Target::Debug);
            one_gpu.set_feature(Target::OpenCL);
            module_name = "debug_opencl";
            break;
        case OpenCL:
            one_gpu.set_feature(Target::OpenCL);
            module_name += "opencl";
            break;
        case MetalDebug:
            one_gpu.set_feature(Target::Debug);
            one_gpu.set_feature(Target::Metal);
            load_metal();
            module_name = "debug_metal";
            break;
        case Metal:
            one_gpu.set_feature(Target::Metal);
            module_name += "metal";
            load_metal();
            break;
        case CUDADebug:
            one_gpu.set_feature(Target::Debug);
            one_gpu.set_feature(Target::CUDA);
            module_name = "debug_cuda";
            break;
        case CUDA:
            one_gpu.set_feature(Target::CUDA);
            module_name += "cuda";
            break;
        case HexagonDebug:
            one_gpu.set_feature(Target::Debug);
            one_gpu.set_feature(Target::HVX);
            module_name = "debug_hexagon";
            break;
        case Hexagon:
            one_gpu.set_feature(Target::HVX);
            module_name += "hexagon";
            break;
        case D3D12ComputeDebug:
            one_gpu.set_feature(Target::Debug);
            one_gpu.set_feature(Target::D3D12Compute);
            module_name = "debug_d3d12compute";
            break;
        case D3D12Compute:
            one_gpu.set_feature(Target::D3D12Compute);
            module_name += "d3d12compute";
#if !defined(_WIN32)
            internal_error << "JIT support for Direct3D 12 is only implemented on Windows 10 and above.\n";
#endif
            break;
        case VulkanDebug:
            one_gpu.set_feature(Target::Debug);
            one_gpu.set_feature(Target::Vulkan);
            load_vulkan();
            module_name = "debug_vulkan";
            break;
        case Vulkan:
            one_gpu.set_feature(Target::Vulkan);
            load_vulkan();
            module_name += "vulkan";
            break;
        case WebGPUDebug:
            one_gpu.set_feature(Target::Debug);
            one_gpu.set_feature(Target::WebGPU);
            module_name = "debug_webgpu";
            load_webgpu();
            break;
        case WebGPU:
            one_gpu.set_feature(Target::WebGPU);
            module_name += "webgpu";
            load_webgpu();
            break;
        default:
            module_name = "shared runtime";
            break;
        }

        // This function is protected by a mutex so this is thread safe.
        auto module =
            get_initial_module_for_target(one_gpu,
                                          runtime.jit_module->context.get(),
                                          true,
                                          runtime_kind != MainShared);
        if (for_module) {
            clone_target_options(*for_module, *module);
        } else {
            CodeGen_LLVM::new_for_target(one_gpu.with_implied_features(),
                                         *runtime.jit_module->context)
                ->apply_target_options(*module);
        }
        module->setModuleIdentifier(module_name);

        if (one_gpu.has_feature(Target::TSAN)) {
            CodeGen_LLVM::instrument_module_for_tsan(*module);
        }

        std::set<std::string> halide_exports_unique;

        // Enumerate the functions.
        for (auto &f : *module) {
            // LLVM_Runtime_Linker has marked everything that should be exported as weak
            if (f.hasWeakLinkage()) {
                halide_exports_unique.insert(get_llvm_function_name(f));
            }
        }

        std::vector<std::string> halide_exports(halide_exports_unique.begin(), halide_exports_unique.end());

        runtime.compile_module(std::move(module), "", target, deps, halide_exports);

        if (runtime_kind == MainShared) {
            runtime_internal_handlers.custom_print =
                hook_function(runtime.exports(), "halide_set_custom_print", print_handler);

            runtime_internal_handlers.custom_malloc =
                hook_function(runtime.exports(), "halide_set_custom_malloc", malloc_handler);

            runtime_internal_handlers.custom_free =
                hook_function(runtime.exports(), "halide_set_custom_free", free_handler);

            runtime_internal_handlers.custom_do_task =
                hook_function(runtime.exports(), "halide_set_custom_do_task", do_task_handler);

            runtime_internal_handlers.custom_do_par_for =
                hook_function(runtime.exports(), "halide_set_custom_do_par_for", do_par_for_handler);

            runtime_internal_handlers.custom_error =
                hook_function(runtime.exports(), "halide_set_error_handler", error_handler_handler);

            runtime_internal_handlers.custom_trace =
                hook_function(runtime.exports(), "halide_set_custom_trace", trace_handler);

            runtime_internal_handlers.custom_get_symbol =
                hook_function(runtime.exports(), "halide_set_custom_get_symbol", get_symbol_handler);

            runtime_internal_handlers.custom_load_library =
                hook_function(runtime.exports(), "halide_set_custom_load_library", load_library_handler);

            runtime_internal_handlers.custom_get_library_symbol =
                hook_function(runtime.exports(), "halide_set_custom_get_library_symbol", get_library_symbol_handler);

            active_handlers = runtime_internal_handlers;
            merge_handlers(active_handlers, default_handlers);

            if (default_cache_size != 0) {
                runtime.memoization_cache_set_size(default_cache_size);
            }

            if (default_trace_file != -1) {
                runtime.set_trace_file(default_trace_file);
            }

            if (keep_awake_count > 0) {
                runtime.thread_pool_keep_awake(true);
                keep_awake_applied = true;
            }

            runtime.jit_module->name = "MainShared";
        } else {
            runtime.jit_module->name = "GPU";

            // There are two versions of these cuda context
            // management handlers we could use - one in the cuda
            // module, and one in the cuda-debug module. If both
            // modules are in use, we'll just want to use one of
            // them, so that we don't needlessly create two cuda
            // contexts. We'll use whichever was first
            // created. The second one will then declare a
            // dependency on the first one, to make sure things
            // are destroyed in the correct order.

            if (runtime_kind == CUDA || runtime_kind == CUDADebug) {
                if (!runtime_internal_handlers.custom_cuda_acquire_context) {
                    // Neither module has been created.
                    runtime_internal_handlers.custom_cuda_acquire_context =
                        hook_function(runtime.exports(), "halide_set_cuda_acquire_context", cuda_acquire_context_handler);

                    runtime_internal_handlers.custom_cuda_release_context =
                        hook_function(runtime.exports(), "halide_set_cuda_release_context", cuda_release_context_handler);

                    runtime_internal_handlers.custom_cuda_get_stream =
                        hook_function(runtime.exports(), "halide_set_cuda_get_stream", cuda_get_stream_handler);

                    active_handlers = runtime_internal_handlers;
                    merge_handlers(active_handlers, default_handlers);
                } else if (runtime_kind == CUDA) {
                    // The CUDADebug module has already been created.
                    // Use the context in the CUDADebug module and add
                    // a dependence edge from the CUDA module to it.
                    runtime.add_dependency(shared_runtimes(CUDADebug));
                } else {
                    // The CUDA module has already been created.
                    runtime.add_dependency(shared_runtimes(CUDA));
                }
            }

            // The same reasoning as for CUDA above applies to each of
            // the other GPU backends: the debug and non-debug modules
            // share a single set of context management handlers, and
            // whichever module is created second declares a dependency
            // on the first so things are destroyed in the correct order.

            if (runtime_kind == OpenCL || runtime_kind == OpenCLDebug) {
                if (!runtime_internal_handlers.custom_opencl_acquire_context) {
                    // Neither module has been created.
                    runtime_internal_handlers.custom_opencl_acquire_context =
                        hook_function(runtime.exports(), "halide_set_acquire_cl_context", opencl_acquire_context_handler);

                    runtime_internal_handlers.custom_opencl_release_context =
                        hook_function(runtime.exports(), "halide_set_release_cl_context", opencl_release_context_handler);

                    active_handlers = runtime_internal_handlers;
                    merge_handlers(active_handlers, default_handlers);
                } else if (runtime_kind == OpenCL) {
                    runtime.add_dependency(shared_runtimes(OpenCLDebug));
                } else {
                    runtime.add_dependency(shared_runtimes(OpenCL));
                }
            }

            if (runtime_kind == Metal || runtime_kind == MetalDebug) {
                if (!runtime_internal_handlers.custom_metal_acquire_context) {
                    // Neither module has been created.
                    runtime_internal_handlers.custom_metal_acquire_context =
                        hook_function(runtime.exports(), "halide_set_metal_acquire_context", metal_acquire_context_handler);

                    runtime_internal_handlers.custom_metal_release_context =
                        hook_function(runtime.exports(), "halide_set_metal_release_context", metal_release_context_handler);

                    active_handlers = runtime_internal_handlers;
                    merge_handlers(active_handlers, default_handlers);
                } else if (runtime_kind == Metal) {
                    runtime.add_dependency(shared_runtimes(MetalDebug));
                } else {
                    runtime.add_dependency(shared_runtimes(Metal));
                }
            }

            if (runtime_kind == D3D12Compute || runtime_kind == D3D12ComputeDebug) {
                if (!runtime_internal_handlers.custom_d3d12compute_acquire_context) {
                    // Neither module has been created.
                    runtime_internal_handlers.custom_d3d12compute_acquire_context =
                        hook_function(runtime.exports(), "halide_set_d3d12compute_acquire_context", d3d12compute_acquire_context_handler);

                    runtime_internal_handlers.custom_d3d12compute_release_context =
                        hook_function(runtime.exports(), "halide_set_d3d12compute_release_context", d3d12compute_release_context_handler);

                    active_handlers = runtime_internal_handlers;
                    merge_handlers(active_handlers, default_handlers);
                } else if (runtime_kind == D3D12Compute) {
                    runtime.add_dependency(shared_runtimes(D3D12ComputeDebug));
                } else {
                    runtime.add_dependency(shared_runtimes(D3D12Compute));
                }
            }

            if (runtime_kind == Vulkan || runtime_kind == VulkanDebug) {
                if (!runtime_internal_handlers.custom_vulkan_acquire_context) {
                    // Neither module has been created.
                    runtime_internal_handlers.custom_vulkan_acquire_context =
                        hook_function(runtime.exports(), "halide_set_vulkan_acquire_context", vulkan_acquire_context_handler);

                    runtime_internal_handlers.custom_vulkan_release_context =
                        hook_function(runtime.exports(), "halide_set_vulkan_release_context", vulkan_release_context_handler);

                    active_handlers = runtime_internal_handlers;
                    merge_handlers(active_handlers, default_handlers);
                } else if (runtime_kind == Vulkan) {
                    runtime.add_dependency(shared_runtimes(VulkanDebug));
                } else {
                    runtime.add_dependency(shared_runtimes(Vulkan));
                }
            }

            if (runtime_kind == WebGPU || runtime_kind == WebGPUDebug) {
                if (!runtime_internal_handlers.custom_webgpu_acquire_context) {
                    // Neither module has been created.
                    runtime_internal_handlers.custom_webgpu_acquire_context =
                        hook_function(runtime.exports(), "halide_set_webgpu_acquire_context", webgpu_acquire_context_handler);

                    runtime_internal_handlers.custom_webgpu_release_context =
                        hook_function(runtime.exports(), "halide_set_webgpu_release_context", webgpu_release_context_handler);

                    active_handlers = runtime_internal_handlers;
                    merge_handlers(active_handlers, default_handlers);
                } else if (runtime_kind == WebGPU) {
                    runtime.add_dependency(shared_runtimes(WebGPUDebug));
                } else {
                    runtime.add_dependency(shared_runtimes(WebGPU));
                }
            }
        }

        uint64_t arg_addr = llvm::cantFail(runtime.jit_module->JIT->lookup("halide_jit_module_argument"))
                                .getValue();
        internal_assert(arg_addr != 0);
        *((void **)arg_addr) = runtime.jit_module.get();

        uint64_t fun_addr = llvm::cantFail(runtime.jit_module->JIT->lookup("halide_jit_module_adjust_ref_count"))
                                .getValue();
        internal_assert(fun_addr != 0);
        *(void (**)(void *arg, int32_t count))fun_addr = &adjust_module_ref_count;
    }
    return runtime;
}

}  // anonymous namespace

/* Shared runtimes are stored as global state. The set needed is
 * determined from the target and the retrieved. If one does not exist
 * yet, it is made on the fly from the compiled in bitcode of the
 * runtime modules. As with all JITModules, the shared runtime is ref
 * counted, but a global keeps one ref alive until shutdown or when
 * JITSharedRuntime::release_all is called. If
 * JITSharedRuntime::release_all is called, the global state is reset
 * and any newly compiled Funcs will get a new runtime. */
std::vector<JITModule> JITSharedRuntime::get(llvm::Module *for_module, const Target &target, bool create) {
    std::scoped_lock lock(shared_runtimes_mutex);

    std::vector<JITModule> result;

    JITModule m = make_module(for_module, target, MainShared, result, create);
    if (m.compiled()) {
        result.push_back(m);
    }

    // Add all requested GPU modules, each only depending on the main shared runtime.
    std::vector<JITModule> gpu_modules;
    if (target.has_feature(Target::OpenCL)) {
        auto kind = target.has_feature(Target::Debug) ? OpenCLDebug : OpenCL;
        JITModule m = make_module(for_module, target, kind, result, create);
        if (m.compiled()) {
            result.push_back(m);
        }
    }
    if (target.has_feature(Target::Metal)) {
        auto kind = target.has_feature(Target::Debug) ? MetalDebug : Metal;
        JITModule m = make_module(for_module, target, kind, result, create);
        if (m.compiled()) {
            result.push_back(m);
        }
    }
    if (target.has_feature(Target::CUDA)) {
        auto kind = target.has_feature(Target::Debug) ? CUDADebug : CUDA;
        JITModule m = make_module(for_module, target, kind, result, create);
        if (m.compiled()) {
            result.push_back(m);
        }
    }
    if (target.has_feature(Target::HVX)) {
        auto kind = target.has_feature(Target::Debug) ? HexagonDebug : Hexagon;
        JITModule m = make_module(for_module, target, kind, result, create);
        if (m.compiled()) {
            result.push_back(m);
        }
    }
    if (target.has_feature(Target::D3D12Compute)) {
        auto kind = target.has_feature(Target::Debug) ? D3D12ComputeDebug : D3D12Compute;
        JITModule m = make_module(for_module, target, kind, result, create);
        if (m.compiled()) {
            result.push_back(m);
        }
    }
    if (target.has_feature(Target::Vulkan)) {
        auto kind = target.has_feature(Target::Debug) ? VulkanDebug : Vulkan;
        JITModule m = make_module(for_module, target, kind, result, create);
        if (m.compiled()) {
            result.push_back(m);
        }
    }
    if (target.has_feature(Target::WebGPU)) {
        auto kind = target.has_feature(Target::Debug) ? WebGPUDebug : WebGPU;
        JITModule m = make_module(for_module, target, kind, result, create);
        if (m.compiled()) {
            result.push_back(m);
        }
    }
    return result;
}

void JITSharedRuntime::populate_jit_handlers(JITUserContext *jit_user_context, const JITHandlers &handlers) {
    // Take the active global handlers
    JITHandlers merged = active_handlers;
    // Clobber with any custom handlers set on the pipeline
    merge_handlers(merged, handlers);
    // Clobber with any custom handlers set on the call
    merge_handlers(merged, jit_user_context->handlers);
    jit_user_context->handlers = merged;
}

void JITSharedRuntime::release_all() {
    std::scoped_lock lock(shared_runtimes_mutex);

    // Compiled pipelines may keep the old runtime alive, so let its thread
    // pool sleep. A new runtime picks up the reference when it's created.
    if (keep_awake_applied) {
        shared_runtimes(MainShared).thread_pool_keep_awake(false);
        keep_awake_applied = false;
    }

    for (int i = MaxRuntimeKind; i > 0; i--) {
        shared_runtimes((RuntimeKind)(i - 1)) = JITModule();
    }
}

JITHandlers JITSharedRuntime::set_default_handlers(const JITHandlers &handlers) {
    JITHandlers result = default_handlers;
    default_handlers = handlers;
    active_handlers = runtime_internal_handlers;
    merge_handlers(active_handlers, default_handlers);
    return result;
}

void JITSharedRuntime::memoization_cache_set_size(int64_t size) {
    std::scoped_lock lock(shared_runtimes_mutex);

    if (size != default_cache_size) {
        default_cache_size = size;
        shared_runtimes(MainShared).memoization_cache_set_size(size);
    }
}

void JITSharedRuntime::memoization_cache_evict(uint64_t eviction_key) {
    std::scoped_lock lock(shared_runtimes_mutex);
    shared_runtimes(MainShared).memoization_cache_evict(eviction_key);
}

void JITSharedRuntime::reuse_device_allocations(bool b) {
    std::scoped_lock lock(shared_runtimes_mutex);
    shared_runtimes(MainShared).reuse_device_allocations(b);
}

void JITSharedRuntime::set_trace_file(int fd) {
    std::scoped_lock lock(shared_runtimes_mutex);
    default_trace_file = fd;
    shared_runtimes(MainShared).set_trace_file(fd);
}

int JITSharedRuntime::get_num_threads() {
    std::scoped_lock lock(shared_runtimes_mutex);
    return shared_runtimes(MainShared).get_num_threads();
}

int JITSharedRuntime::set_num_threads(int n) {
    std::scoped_lock lock(shared_runtimes_mutex);
    return shared_runtimes(MainShared).set_num_threads(n);
}

int JITSharedRuntime::thread_pool_keep_awake(bool keep_awake) {
    std::scoped_lock lock(shared_runtimes_mutex);
    // The MainShared runtime holds a single reference while keep_awake_count
    // is positive, so that references can be acquired before it exists.
    if (keep_awake) {
        if (keep_awake_count++ == 0 && shared_runtimes(MainShared).compiled()) {
            shared_runtimes(MainShared).thread_pool_keep_awake(true);
            keep_awake_applied = true;
        }
    } else {
        user_assert(keep_awake_count > 0)
            << "JITSharedRuntime::thread_pool_keep_awake(false) called without a "
            << "matching JITSharedRuntime::thread_pool_keep_awake(true).\n";
        if (--keep_awake_count == 0 && keep_awake_applied) {
            shared_runtimes(MainShared).thread_pool_keep_awake(false);
            keep_awake_applied = false;
        }
    }
    return keep_awake_count;
}

void *JITSharedRuntime::find_symbol(const Target &target, const std::string &name) {
    for (const JITModule &m : JITSharedRuntime::get(nullptr, target, false)) {
        JITModule::Symbol sym = m.find_symbol_by_name(name);
        if (sym.address) {
            return sym.address;
        }
    }
    return nullptr;
}

JITCache::JITCache(Target jit_target,
                   std::vector<Argument> arguments,
                   std::map<std::string, JITExtern> jit_externs,
                   JITModule jit_module,
                   WasmModule wasm_module)
    : jit_target(jit_target),  // clang-tidy complains that this is "trivially copyable" and std::move shouldn't be here, grr
      arguments(std::move(arguments)),
      jit_externs(std::move(jit_externs)),
      jit_module(std::move(jit_module)),
      wasm_module(std::move(wasm_module)) {
}

Target JITCache::get_compiled_jit_target() const {
    // This essentially is just a getter for contents->jit_target,
    // but also reality-checks that the status of the jit_module and/or wasm_module
    // match what we expect.
    const bool has_wasm = wasm_module.contents.defined();
    const bool has_native = jit_module.compiled();
    if (jit_target.arch == Target::WebAssembly) {
        internal_assert(has_wasm && !has_native);
    } else if (!jit_target.has_unknowns()) {
        internal_assert(!has_wasm && has_native);
    } else {
        internal_assert(!has_wasm && !has_native);
    }
    return jit_target;
}

int JITCache::call_jit_code(const void *const *args) {
    if (consume_jit_execution_debug()) {
        debug(4, "jit-execution") << "Running JIT code\n";
    }
#if defined(__has_feature)
#if __has_feature(memory_sanitizer)
    user_warning << "MSAN does not support JIT compilers of any sort, and will report "
                    "false positives when used in conjunction with the Halide JIT. "
                    "If you need to test with MSAN enabled, you must use ahead-of-time "
                    "compilation for Halide code.";
#endif
#endif
    if (get_compiled_jit_target().arch == Target::WebAssembly) {
        internal_assert(wasm_module.contents.defined());
        return wasm_module.run(args);
    } else {
        auto argv_wrapper = jit_module.argv_function();
        internal_assert(argv_wrapper != nullptr);
        return argv_wrapper(args);
    }
}

void JITCache::finish_profiling(JITUserContext *context) {
    // If we're profiling, report runtimes and reset profiler stats.
    if (jit_target.has_feature(Target::Profile) || jit_target.has_feature(Target::ProfileByTimer)) {
        JITModule::Symbol report_sym = jit_module.find_symbol_by_name("halide_profiler_report");
        JITModule::Symbol reset_sym = jit_module.find_symbol_by_name("halide_profiler_reset");
        if (report_sym.address && reset_sym.address) {
            void (*report_fn_ptr)(JITUserContext *) = (void (*)(JITUserContext *))(report_sym.address);
            report_fn_ptr(context);

            void (*reset_fn_ptr)() = (void (*)())(reset_sym.address);
            reset_fn_ptr();
        }
    }
}

void JITErrorBuffer::concat(const char *message) {
    size_t len = strlen(message);

    if (len && message[len - 1] != '\n') {
        // Claim some extra space for a newline.
        len++;
    }

    // Atomically claim some space in the buffer
    size_t old_end = end.fetch_add(len);

    if (old_end + len >= MaxBufSize - 1) {
        // Out of space
        return;
    }

    for (size_t i = 0; i < len - 1; i++) {
        buf[old_end + i] = message[i];
    }
    if (buf[old_end + len - 2] != '\n') {
        buf[old_end + len - 1] = '\n';
    }
}

std::string JITErrorBuffer::str() const {
    return std::string(buf, end);
}

/*static*/ void JITErrorBuffer::handler(JITUserContext *ctx, const char *message) {
    if (ctx && ctx->error_buffer) {
        ctx->error_buffer->concat(message);
    }
}

JITFuncCallContext::JITFuncCallContext(JITUserContext *context, const JITHandlers &pipeline_handlers)
    : context(context) {
    custom_error_handler = ((context->handlers.custom_error != nullptr &&
                             context->handlers.custom_error != JITErrorBuffer::handler) ||
                            pipeline_handlers.custom_error != nullptr);
    // Hook the error handler if not set
    if (!custom_error_handler) {
        context->handlers.custom_error = JITErrorBuffer::handler;
    }

    // Add the handlers stored in the pipeline for anything else
    // not set, then for anything still not set, use the global
    // active handlers.
    JITSharedRuntime::populate_jit_handlers(context, pipeline_handlers);
    context->error_buffer = &error_buffer;

    debug(2) << "custom_print: " << (void *)context->handlers.custom_print << "\n"
             << "custom_malloc: " << (void *)context->handlers.custom_malloc << "\n"
             << "custom_free: " << (void *)context->handlers.custom_free << "\n"
             << "custom_do_task: " << (void *)context->handlers.custom_do_task << "\n"
             << "custom_do_par_for: " << (void *)context->handlers.custom_do_par_for << "\n"
             << "custom_error: " << (void *)context->handlers.custom_error << "\n"
             << "custom_trace: " << (void *)context->handlers.custom_trace << "\n";
}

void JITFuncCallContext::finalize(int exit_status) {
    // Only report the errors if no custom error handler was installed
    if (exit_status && !custom_error_handler) {
        std::string output = error_buffer.str();
        if (output.empty()) {
            output = ("The pipeline returned exit status " +
                      std::to_string(exit_status) +
                      " but halide_error was never called.\n");
        }
        halide_runtime_error << output;
        error_buffer.end = 0;
    }
}

}  // namespace Internal

ThreadPoolKeepAwake::ThreadPoolKeepAwake() {
    Internal::JITSharedRuntime::thread_pool_keep_awake(true);
}

ThreadPoolKeepAwake::~ThreadPoolKeepAwake() {
    Internal::JITSharedRuntime::thread_pool_keep_awake(false);
}

}  // namespace Halide
