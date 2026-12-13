#include "shim_registry.h"

#include <cstdint>
#include <cstdlib>
#include <time.h>

namespace outlast::shims::win32_misc {

namespace {

void stub_zero(CPUContext* ctx) noexcept { ctx->rax = 0; }

// SHGetFolderPathW(hwnd, csidl, hToken, flags, pszPath): the old stub wrote nothing, so the game
// appended "My Games\\Outlast..." to stale buffer contents. Return a fixed documents folder.
void sh_get_folder_path(CPUContext* ctx) noexcept {
    const uint64_t out = mem_read<uint64_t>(ctx->rsp + 0x28);
    if (out != 0) {
        const char16_t* p = u"C:\\Users\\Outlast\\Documents";
        size_t n = 0;
        for (; p[n]; ++n) mem_write<uint16_t>(out + n * 2, static_cast<uint16_t>(p[n]));
        mem_write<uint16_t>(out + n * 2, 0);
    }
    ctx->rax = 0;  // S_OK
}
void stub_one(CPUContext* ctx) noexcept { ctx->rax = 1; }

// ---------------------------------------------------------------------------
// Fake DirectInput8: one object type for IDirectInput8 and IDirectInputDevice8.
// Every method returns DI_OK; devices report "no buffered data" and a zeroed state.
// Input from the touch controls will be wired into GetDeviceState/GetDeviceData later.
// ---------------------------------------------------------------------------
struct FakeDiVtbl {
    uint64_t methods[64]{};
};
struct FakeDiObject {
    const FakeDiVtbl* vtbl = nullptr;
    uint32_t ref_count = 1;
};

template <LiftedFunc Fn>
void di_thunk(CPUContext* ctx) noexcept {
    Fn(ctx);
    ctx->rsp += 8;  // called through the dispatch table: pop the caller's return address
}
template <LiftedFunc Fn>
uint64_t di_method() noexcept {
    const uint64_t va = reinterpret_cast<uint64_t>(&di_thunk<Fn>);
    register_lifted_func(va, &di_thunk<Fn>);
    return va;
}

FakeDiObject g_fake_di_device;
FakeDiObject g_fake_di;

void di_ok(CPUContext* ctx) noexcept { ctx->rax = 0; }
void di_query_interface(CPUContext* ctx) noexcept {
    if (ctx->r8 != 0) {
        mem_write<uint64_t>(ctx->r8, ctx->rcx);
    }
    ctx->rax = 0;
}
void di_add_ref(CPUContext* ctx) noexcept { ctx->rax = 2; }
void di_release(CPUContext* ctx) noexcept { ctx->rax = 1; }
// IDirectInput8::CreateDevice(this, rguid, ppDevice, punkOuter)
void di_create_device(CPUContext* ctx) noexcept {
    if (ctx->r8 != 0) {
        mem_write<uint64_t>(ctx->r8, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&g_fake_di_device)));
    }
    ctx->rax = 0;
}
// IDirectInputDevice8::GetDeviceState(this, cbData, lpvData): all keys/buttons up
void di_get_device_state(CPUContext* ctx) noexcept {
    const uint64_t size = ctx->rdx & 0xFFFFU;
    for (uint64_t i = 0; ctx->r8 != 0 && i < size; ++i) {
        mem_write<uint8_t>(ctx->r8 + i, 0);
    }
    ctx->rax = 0;
}
// IDirectInputDevice8::GetDeviceData(this, cbObjectData, rgdod, pdwInOut, flags): no events
void di_get_device_data(CPUContext* ctx) noexcept {
    if (ctx->r9 != 0) {
        mem_write<uint32_t>(ctx->r9, 0);
    }
    ctx->rax = 0;
}

const FakeDiVtbl& di_vtbl() noexcept {
    static const FakeDiVtbl v = []() {
        FakeDiVtbl t{};
        for (auto& m : t.methods) m = di_method<&di_ok>();
        t.methods[0] = di_method<&di_query_interface>();
        t.methods[1] = di_method<&di_add_ref>();
        t.methods[2] = di_method<&di_release>();
        t.methods[3] = di_method<&di_create_device>();  // IDirectInput8::CreateDevice
        t.methods[9] = di_method<&di_get_device_state>();  // IDirectInputDevice8::GetDeviceState
        t.methods[10] = di_method<&di_get_device_data>();  // IDirectInputDevice8::GetDeviceData
        return t;
    }();
    return v;
}

// DirectInput8Create(hinst, version, riid, ppvOut, punkOuter): IAT shim, no return pop
void dinput8_create(CPUContext* ctx) noexcept {
    g_fake_di.vtbl = &di_vtbl();
    g_fake_di_device.vtbl = &di_vtbl();
    if (ctx->r9 != 0) {
        mem_write<uint64_t>(ctx->r9, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&g_fake_di)));
    }
    ctx->rax = 0;
}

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
    register_shim("SHELL32.DLL", "SHGetFolderPathW", &sh_get_folder_path);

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
    register_shim("DINPUT8.DLL", "DirectInput8Create", &dinput8_create);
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
