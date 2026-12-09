#include "shim_registry.h"

#include <cstdint>
#include <cstdlib>
#include <time.h>

namespace outlast::shims::win32_misc {

namespace {

void stub_zero(CPUContext* ctx) noexcept { ctx->rax = 0; }
void stub_one(CPUContext* ctx) noexcept { ctx->rax = 1; }

void winmm_timeGetTime(CPUContext* ctx) noexcept {
    struct timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    const uint64_t ms = static_cast<uint64_t>(ts.tv_sec) * 1000ULL +
                        static_cast<uint64_t>(ts.tv_nsec) / 1000000ULL;
    ctx->rax = static_cast<uint32_t>(ms);
}

void tbb_malloc(CPUContext* ctx) noexcept {
    ctx->rax = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(
        std::malloc(static_cast<size_t>(ctx->rcx))));
}

void tbb_realloc(CPUContext* ctx) noexcept {
    ctx->rax = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(
        std::realloc(mem_translate(ctx->rcx), static_cast<size_t>(ctx->rdx))));
}

void tbb_free(CPUContext* ctx) noexcept {
    if (ctx->rcx != 0) {
        std::free(mem_translate(ctx->rcx));
    }
    ctx->rax = 0;
}

void ole_CoTaskMemAlloc(CPUContext* ctx) noexcept {
    ctx->rax = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(
        std::malloc(static_cast<size_t>(ctx->rcx))));
}

void ole_CoTaskMemFree(CPUContext* ctx) noexcept {
    if (ctx->rcx != 0) {
        std::free(mem_translate(ctx->rcx));
    }
    ctx->rax = 0;
}

}  // namespace

void register_win32_misc_shims() {
    // ADVAPI32.DLL (7)
    static constexpr const char* kAdvapi[] = {
        "RegCloseKey", "RegQueryValueExW", "RegOpenKeyExA", "RegEnumKeyExA",
        "RegOpenKeyExW", "RegQueryInfoKeyW", "GetUserNameW"
    };
    for (const char* s : kAdvapi) {
        register_shim("ADVAPI32.DLL", s, &stub_zero);
    }

    // SHELL32.DLL (3)
    register_shim("SHELL32.DLL", "CommandLineToArgvW", &stub_zero);
    register_shim("SHELL32.DLL", "ShellExecuteW", &stub_one);
    register_shim("SHELL32.DLL", "SHGetFolderPathW", &stub_zero);

    // OLE32.DLL (10) & OLEAUT32.DLL (4)
    register_shim("OLE32.DLL", "CoTaskMemAlloc", &ole_CoTaskMemAlloc);
    register_shim("OLE32.DLL", "CoTaskMemFree", &ole_CoTaskMemFree);
    static constexpr const char* kOle[] = {
        "CoCreateGuid", "CoUninitialize", "StringFromGUID2", "CoCreateInstance",
        "CoInitialize", "CoSetProxyBlanket", "CoInitializeEx", "CoFreeUnusedLibraries"
    };
    for (const char* s : kOle) {
        register_shim("OLE32.DLL", s, &stub_zero);
    }
    static constexpr const char* kOleAut[] = {
        "Ordinal_150", "Ordinal_7", "Ordinal_2", "Ordinal_6"
    };
    for (const char* s : kOleAut) {
        register_shim("OLEAUT32.DLL", s, &stub_zero);
    }

    // WINMM.DLL (3)
    register_shim("WINMM.DLL", "timeGetTime", &winmm_timeGetTime);
    register_shim("WINMM.DLL", "timeBeginPeriod", &stub_zero);
    register_shim("WINMM.DLL", "timeEndPeriod", &stub_zero);

    // TBBMALLOC.DLL (3)
    register_shim("TBBMALLOC.DLL", "scalable_malloc", &tbb_malloc);
    register_shim("TBBMALLOC.DLL", "scalable_realloc", &tbb_realloc);
    register_shim("TBBMALLOC.DLL", "scalable_free", &tbb_free);

    // PSAPI.DLL (2), FAULTREP.DLL (1), DINPUT8.DLL (1), IPHLPAPI.DLL (1)
    register_shim("PSAPI.DLL", "GetPerformanceInfo", &stub_one);
    register_shim("PSAPI.DLL", "GetProcessMemoryInfo", &stub_one);
    register_shim("FAULTREP.DLL", "ReportFault", &stub_zero);
    register_shim("DINPUT8.DLL", "DirectInput8Create", &stub_zero);
    register_shim("IPHLPAPI.DLL", "GetAdaptersInfo", &stub_zero);

    // DBGHELP.DLL (12)
    static constexpr const char* kDbgHelp[] = {
        "SymGetSymFromAddr64", "SymGetLineFromAddr64", "SymGetModuleInfo64",
        "SymGetOptions", "SymLoadModule64", "SymSetSearchPath", "SymInitialize",
        "MiniDumpWriteDump", "SymSetOptions", "SymGetModuleBase64",
        "SymFunctionTableAccess64", "StackWalk64"
    };
    for (const char* s : kDbgHelp) {
        register_shim("DBGHELP.DLL", s, &stub_zero);
    }
}

}  // namespace outlast::shims::win32_misc
