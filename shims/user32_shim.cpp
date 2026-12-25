#include "shim_registry.h"

#include <time.h>

#include <atomic>
#include <cstdint>
#include <cstring>

namespace outlast::shims::user32 {

namespace {

constexpr uint64_t kDummyHwnd = 0x10000ULL;
constexpr uint64_t kDummyHdc = 0x20000ULL;
constexpr uint64_t kDummyHmonitor = 0x30000ULL;

std::atomic<int32_t> g_surface_width{outlast::shims::kRenderWidth};
std::atomic<int32_t> g_surface_height{outlast::shims::kRenderHeight};
std::atomic<bool> g_quit_requested{false};

struct WinRect {
    int32_t left;
    int32_t top;
    int32_t right;
    int32_t bottom;
};

void stub_zero(CPUContext* ctx) noexcept { ctx->rax = 0; }
void stub_one(CPUContext* ctx) noexcept { ctx->rax = 1; }
void stub_hwnd(CPUContext* ctx) noexcept { ctx->rax = kDummyHwnd; }

}  // namespace

void set_android_surface_size(int32_t width, int32_t height) noexcept {
    if (width > 0 && height > 0) {
        g_surface_width.store(width, std::memory_order_relaxed);
        g_surface_height.store(height, std::memory_order_relaxed);
    }
}

void GetSystemMetrics(CPUContext* ctx) noexcept {
    const int32_t idx = static_cast<int32_t>(ctx->rcx);
    if (idx == 0) {  // SM_CXSCREEN
        ctx->rax = static_cast<uint64_t>(g_surface_width.load(std::memory_order_relaxed));
    } else if (idx == 1) {  // SM_CYSCREEN
        ctx->rax = static_cast<uint64_t>(g_surface_height.load(std::memory_order_relaxed));
    } else {
        ctx->rax = 0;
    }
}

void GetClientRect(CPUContext* ctx) noexcept {
    if (ctx->rdx != 0) {
        const WinRect r{0, 0, g_surface_width.load(std::memory_order_relaxed),
                        g_surface_height.load(std::memory_order_relaxed)};
        mem_write<WinRect>(ctx->rdx, r);
    }
    ctx->rax = 1;
}

void GetWindowRect(CPUContext* ctx) noexcept {
    GetClientRect(ctx);
}

void GetDC(CPUContext* ctx) noexcept { (void)ctx; ctx->rax = kDummyHdc; }
void ReleaseDC(CPUContext* ctx) noexcept { ctx->rax = 1; }
void MonitorFromWindow(CPUContext* ctx) noexcept { (void)ctx; ctx->rax = kDummyHmonitor; }

void PeekMessageW(CPUContext* ctx) noexcept {
    if (g_quit_requested.load(std::memory_order_relaxed) && ctx->rcx != 0) {
        // MSG.message at offset 8 (uint32_t), WM_QUIT = 0x0012
        mem_write<uint32_t>(ctx->rcx + 8, 0x0012U);
        ctx->rax = 1;
        return;
    }
    ctx->rax = 0;  // No pending Win32 messages
}

void GetMessageW(CPUContext* ctx) noexcept {
    if (g_quit_requested.load(std::memory_order_relaxed)) {
        ctx->rax = 0;
        return;
    }
    // Real GetMessage blocks until a message arrives. We have no message source yet, so
    // wait a few ms and hand back WM_NULL; otherwise message loops spin at 100% CPU.
    struct timespec ts{0, 4 * 1000 * 1000};
    ::nanosleep(&ts, nullptr);
    if (ctx->rcx != 0) {
        mem_write<uint64_t>(ctx->rcx + 0, 0);   // hwnd
        mem_write<uint32_t>(ctx->rcx + 8, 0);   // message = WM_NULL
    }
    ctx->rax = 1;
}

void PostQuitMessage(CPUContext* ctx) noexcept {
    (void)ctx;
    g_quit_requested.store(true, std::memory_order_relaxed);
    ctx->rax = 0;
}

void GetCursorPos(CPUContext* ctx) noexcept {
    if (ctx->rcx != 0) {
        mem_write<int32_t>(ctx->rcx, g_surface_width.load(std::memory_order_relaxed) / 2);
        mem_write<int32_t>(ctx->rcx + 4, g_surface_height.load(std::memory_order_relaxed) / 2);
    }
    ctx->rax = 1;
}

void GetKeyboardState(CPUContext* ctx) noexcept {
    if (ctx->rcx != 0) {
        std::memset(mem_translate(ctx->rcx), 0, 256);
    }
    ctx->rax = 1;
}

void MessageBoxA(CPUContext* ctx) noexcept {
    const char* text = reinterpret_cast<const char*>(mem_translate(ctx->rdx));
    const char* caption = reinterpret_cast<const char*>(mem_translate(ctx->r8));
    std::string msg = std::string("[") + (caption ? caption : "") + "] " + (text ? text : "");
    trace_shim_msg("MessageBoxA", msg);
    ctx->rax = 1;  // IDOK
}

void MessageBoxW(CPUContext* ctx) noexcept {
    const uint16_t* text_w = reinterpret_cast<const uint16_t*>(mem_translate(ctx->rdx));
    const uint16_t* cap_w = reinterpret_cast<const uint16_t*>(mem_translate(ctx->r8));
    std::string msg = "[" + utf16_to_utf8(cap_w) + "] " + utf16_to_utf8(text_w);
    trace_shim_msg("MessageBoxW", msg);
    ctx->rax = 1;  // IDOK
}

void register_user32_shims() {
    register_shim("USER32.DLL", "GetSystemMetrics", &GetSystemMetrics);
    register_shim("USER32.DLL", "GetClientRect", &GetClientRect);
    register_shim("USER32.DLL", "GetWindowRect", &GetWindowRect);
    register_shim("USER32.DLL", "GetDC", &GetDC);
    register_shim("USER32.DLL", "ReleaseDC", &ReleaseDC);
    register_shim("USER32.DLL", "MonitorFromWindow", &MonitorFromWindow);
    register_shim("USER32.DLL", "PeekMessageW", &PeekMessageW);
    register_shim("USER32.DLL", "GetMessageW", &GetMessageW);
    register_shim("USER32.DLL", "PostQuitMessage", &PostQuitMessage);
    register_shim("USER32.DLL", "MessageBoxA", &MessageBoxA);
    register_shim("USER32.DLL", "MessageBoxW", &MessageBoxW);
    register_shim("USER32.DLL", "GetCursorPos", &GetCursorPos);
    register_shim("USER32.DLL", "GetKeyboardState", &GetKeyboardState);

    static constexpr const char* kHwndSyms[] = {
        "CreateWindowExW", "GetForegroundWindow", "GetActiveWindow",
        "GetFocus", "SetActiveWindow", "SetFocus", "GetTopWindow",
        "GetCapture", "SetCapture"
    };
    for (const char* sym : kHwndSyms) {
        register_shim("USER32.DLL", sym, &stub_hwnd);
    }

    static constexpr const char* kOneSyms[] = {
        "DestroyWindow", "ShowWindow", "UpdateWindow", "AdjustWindowRect",
        "AdjustWindowRectEx", "SetWindowPos", "SetWindowTextW",
        "RegisterClassW", "RegisterClassExW", "UnregisterClassW",
        "TranslateMessage", "DispatchMessageW", "SetCursorPos",
        "ClientToScreen", "ScreenToClient", "SystemParametersInfoW",
        "EnumDisplaySettingsW", "ChangeDisplaySettingsW",
        "GetMonitorInfoW", "SetWindowPlacement", "GetWindowPlacement",
        "ReleaseCapture", "ClipCursor", "GetClipCursor", "ShowCursor"
    };
    for (const char* sym : kOneSyms) {
        register_shim("USER32.DLL", sym, &stub_one);
    }

    static constexpr const char* kZeroSyms[] = {
        "GetWindowThreadProcessId", "GetKeyboardLayoutNameW", "CallWindowProcW",
        "PostThreadMessageW", "GetKeyState", "SetWindowsHookExW",
        "UnhookWindowsHookEx", "SetCursor", "MapWindowPoints",
        "GetCursorInfo", "GetWindowLongW", "CallNextHookEx", "IsIconic",
        "LoadCursorW", "LoadImageW", "InvalidateRect", "BeginPaint",
        "DrawStateW", "GetWindowLongPtrW", "EndPaint", "SetRectEmpty",
        "DialogBoxParamW", "LoadIconW", "EndDialog", "SetForegroundWindow",
        "RegisterHotKey", "UnregisterHotKey", "GetClipboardData",
        "SetWindowLongW", "SetWindowLongPtrW", "ShowOwnedPopups",
        "SendInput", "GetDlgItem", "SetDlgItemTextW",
        "DefWindowProcW", "OpenClipboard", "EmptyClipboard",
        "SetClipboardData", "CloseClipboard", "UnregisterDeviceNotification",
        "RegisterDeviceNotificationW", "GetKeyboardLayout",
        "GetKeyboardLayoutNameA", "ActivateKeyboardLayout",
        "GetKeyboardLayoutList", "MapVirtualKeyW", "GetWindowInfo",
        "ToUnicodeEx", "PostMessageW"
    };
    for (const char* sym : kZeroSyms) {
        register_shim("USER32.DLL", sym, &stub_zero);
    }

    static constexpr const char* kImmSyms[] = {
        "ImmSetCandidateWindow", "ImmSetCompositionWindow", "ImmGetProperty",
        "ImmGetCandidateListW", "ImmSetCompositionStringW", "ImmNotifyIME",
        "ImmSetOpenStatus", "ImmSetConversionStatus", "ImmGetConversionStatus",
        "ImmGetIMEFileNameA", "ImmGetOpenStatus", "ImmGetCompositionStringW",
        "ImmDestroyContext", "ImmGetContext", "ImmCreateContext",
        "ImmAssociateContext", "ImmReleaseContext", "ImmGetDefaultIMEWnd",
        "ImmIsUIMessageW", "ImmGetVirtualKey", "ImmAssociateContextEx"
    };
    for (const char* sym : kImmSyms) {
        register_shim("IMM32.DLL", sym, &stub_zero);
    }
}

}  // namespace outlast::shims::user32
