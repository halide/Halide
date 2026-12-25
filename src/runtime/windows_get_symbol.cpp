#include "HalideRuntime.h"

extern "C" {

#ifdef BITS_64
#define WIN32API
#else
#define WIN32API __stdcall
#endif

typedef unsigned short WCHAR;

int WIN32API MultiByteToWideChar(
    unsigned int CodePage,
    unsigned long dwFlags,
    const char *lpMultiByteStr,
    int cbMultiByte,
    WCHAR *lpWideCharStr,
    int cchWideChar);
WIN32API void *LoadLibraryW(const WCHAR *);
WIN32API void *GetModuleHandleA(const char *);
WIN32API void *GetProcAddress(void *, const char *);
WIN32API unsigned SetErrorMode(unsigned);
#define SEM_FAILCRITICALERRORS 0x0001
#define SEM_NOOPENFILEERRORBOX 0x8000
#define CP_UTF8 65001

WEAK void *halide_default_get_symbol(const char *name) {
    return GetProcAddress(nullptr, name);
}

WEAK void *halide_default_load_library(const char *name) {
    // Suppress dialog windows during library open.
    unsigned old_mode = SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX);
    void *lib = nullptr;
    int wide_len = MultiByteToWideChar(CP_UTF8, 0, name, -1, nullptr, 0);
    if (wide_len > 0) {
        WCHAR *wide_lib = (WCHAR *)malloc(wide_len * sizeof(*wide_lib));
        wide_len = MultiByteToWideChar(CP_UTF8, 0, name, -1, wide_lib, wide_len);
        if (wide_len > 0) {
            lib = LoadLibraryW(wide_lib);
        }
        free(wide_lib);
    }
    SetErrorMode(old_mode);
    return lib;
}

WEAK void *halide_default_get_library_symbol(void *lib, const char *name) {
    return GetProcAddress(lib, name);
}

}  // extern "C"

namespace Halide {
namespace Runtime {
namespace Internal {

WEAK halide_get_symbol_t custom_get_symbol = halide_default_get_symbol;
WEAK halide_load_library_t custom_load_library = halide_default_load_library;
WEAK halide_get_library_symbol_t custom_get_library_symbol = halide_default_get_library_symbol;
WEAK int ucrt_stdio_flush_registered = 0;

}  // namespace Internal
}  // namespace Runtime
}  // namespace Halide

extern "C" {

WEAK void halide_internal_register_ucrt_stdio_flush() {
    if (__atomic_exchange_n(&ucrt_stdio_flush_registered, 1, __ATOMIC_ACQ_REL) != 0) {
        return;
    }

    // GPU driver DLLs on Windows (e.g., D3DSCache.dll, NvMessageBus.dll) can
    // abort LdrShutdownProcess with STATUS_THREAD_IS_TERMINATING during
    // DLL_PROCESS_DETACH if a background driver thread is terminated while
    // holding a lock during ExitProcess. Because dynamic UCRT flushes stdio
    // streams in ucrtbase(d).dll's DLL_PROCESS_DETACH, buffered stdout is lost
    // while the process still exits with code 0. Register _flushall via
    // _crt_atexit so buffered streams are flushed before ExitProcess begins
    // detaching DLLs. _flushall resides in ucrtbase(d).dll itself, so the
    // callback remains valid even if this module or Halide.dll unloads.
    const char *crt_dlls[] = {"ucrtbase.dll", "ucrtbased.dll"};
    for (const char *dll : crt_dlls) {
        void *ucrt = GetModuleHandleA(dll);
        if (!ucrt) {
            continue;
        }
        using atexit_fn_t = int (*)(void (*)());
        using flush_fn_t = void (*)();
        auto crt_atexit = (atexit_fn_t)GetProcAddress(ucrt, "_crt_atexit");
        auto flushall = (flush_fn_t)GetProcAddress(ucrt, "_flushall");
        if (crt_atexit && flushall) {
            crt_atexit(flushall);
        }
    }
}

WEAK halide_get_symbol_t halide_set_custom_get_symbol(halide_get_symbol_t f) {
    halide_get_symbol_t result = custom_get_symbol;
    custom_get_symbol = f;
    return result;
}

WEAK halide_load_library_t halide_set_custom_load_library(halide_load_library_t f) {
    halide_load_library_t result = custom_load_library;
    custom_load_library = f;
    return result;
}

WEAK halide_get_library_symbol_t halide_set_custom_get_library_symbol(halide_get_library_symbol_t f) {
    halide_get_library_symbol_t result = custom_get_library_symbol;
    custom_get_library_symbol = f;
    return result;
}

WEAK void *halide_get_symbol(const char *name) {
    return custom_get_symbol(name);
}

WEAK void *halide_load_library(const char *name) {
    halide_internal_register_ucrt_stdio_flush();
    return custom_load_library(name);
}

WEAK void *halide_get_library_symbol(void *lib, const char *name) {
    return custom_get_library_symbol(lib, name);
}

}  // extern "C"
