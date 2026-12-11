#include "dxvk_adreno_backend.h"
#include "shim_registry.h"

#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>

extern "C" void outlast_report_boot_milestone(const char* milestone) __attribute__((weak));

namespace outlast::shims::graphics {

namespace {

using outlast::gfx::AdrenoConfig;
using outlast::gfx::AdrenoVulkanBackend;
using outlast::gfx::TbdrTransientTarget;
using outlast::gfx::UmaBuffer;

constexpr uint64_t kS_OK = 0;
constexpr uint64_t kE_FAIL = 0x80004005ULL;
constexpr uint64_t kE_INVALIDARG = 0x80070057ULL;

void stub_zero(CPUContext* ctx) noexcept { ctx->rax = 0; }
void stub_one(CPUContext* ctx) noexcept { ctx->rax = 1; }
void stub_s_ok(CPUContext* ctx) noexcept { ctx->rax = kS_OK; }

// Minimal Win64 COM vtable layouts so lifted UE3 DirectX calls have valid vtable targets.
struct ComVtableHeader {
    uint64_t methods[64]{};
};

struct D3D9Object {
    const ComVtableHeader* vtbl = nullptr;
    uint32_t ref_count = 1;
};

struct D3D9DeviceObject {
    const ComVtableHeader* vtbl = nullptr;
    uint32_t ref_count = 1;
    uint32_t current_image_index = 0;
    TbdrTransientTarget depth_gmem{};
    UmaBuffer dynamic_vb{};
};

struct DXGIFactoryObject {
    const ComVtableHeader* vtbl = nullptr;
    uint32_t ref_count = 1;
};

struct D3D11DeviceObject {
    const ComVtableHeader* vtbl = nullptr;
    uint32_t ref_count = 1;
};

struct D3D11ContextObject {
    const ComVtableHeader* vtbl = nullptr;
    uint32_t ref_count = 1;
};

// Lifted code reaches vtable methods through the dispatch table, so each method
// must be registered there and must pop the return address the caller pushed.
template <LiftedFunc Fn>
void com_thunk(CPUContext* ctx) noexcept {
    Fn(ctx);
    ctx->rsp += 8;
}

template <LiftedFunc Fn>
uint64_t com_method() noexcept {
    const uint64_t va = reinterpret_cast<uint64_t>(&com_thunk<Fn>);
    register_lifted_func(va, &com_thunk<Fn>);
    return va;
}

void com_query_interface(CPUContext* ctx) noexcept {
    if (ctx->r8 != 0) {
        mem_write<uint64_t>(ctx->r8, ctx->rcx);
    }
    ctx->rax = kS_OK;
}

void com_add_ref(CPUContext* ctx) noexcept {
    auto* obj = reinterpret_cast<D3D9Object*>(mem_translate(ctx->rcx));
    ctx->rax = (obj != nullptr) ? ++obj->ref_count : 1;
}

void com_release(CPUContext* ctx) noexcept {
    auto* obj = reinterpret_cast<D3D9Object*>(mem_translate(ctx->rcx));
    ctx->rax = (obj != nullptr && obj->ref_count > 0) ? --obj->ref_count : 0;
}

void d3d9_get_adapter_count(CPUContext* ctx) noexcept { ctx->rax = 1; }

void d3d9_get_adapter_display_mode(CPUContext* ctx) noexcept {
    if (ctx->r8 != 0) {
        // D3DDISPLAYMODE: Width, Height, RefreshRate, Format (D3DFMT_X8R8G8B8 = 22)
        mem_write<uint32_t>(ctx->r8 + 0, 1920);
        mem_write<uint32_t>(ctx->r8 + 4, 1080);
        mem_write<uint32_t>(ctx->r8 + 8, 120);
        mem_write<uint32_t>(ctx->r8 + 12, 22);
    }
    ctx->rax = kS_OK;
}

void d3d9_get_device_caps(CPUContext* ctx) noexcept {
    if (ctx->r9 != 0) {
        std::memset(mem_translate(ctx->r9), 0, 304);
        // D3DCAPS9 fields the engine needs to accept the adapter.
        mem_write<uint32_t>(ctx->r9 + 88, 4096);          // MaxTextureWidth
        mem_write<uint32_t>(ctx->r9 + 92, 4096);          // MaxTextureHeight
        mem_write<uint32_t>(ctx->r9 + 152, 8);            // MaxSimultaneousTextures
        mem_write<uint32_t>(ctx->r9 + 188, 16);           // MaxStreams
        mem_write<uint32_t>(ctx->r9 + 196, 0xFFFE0300U);  // VertexShaderVersion 3.0
        mem_write<uint32_t>(ctx->r9 + 200, 256);          // MaxVertexShaderConst
        mem_write<uint32_t>(ctx->r9 + 204, 0xFFFF0300U);  // PixelShaderVersion 3.0
        mem_write<uint32_t>(ctx->r9 + 240, 4);            // NumSimultaneousRTs
    }
    ctx->rax = kS_OK;
}

void d3d9_device_begin_scene(CPUContext* ctx) noexcept {
    auto* dev = reinterpret_cast<D3D9DeviceObject*>(mem_translate(ctx->rcx));
    if (dev != nullptr) {
        (void)AdrenoVulkanBackend::instance().begin_frame(dev->current_image_index);
    }
    ctx->rax = kS_OK;
}

void d3d9_device_present(CPUContext* ctx) noexcept {
    auto* dev = reinterpret_cast<D3D9DeviceObject*>(mem_translate(ctx->rcx));
    if (dev != nullptr) {
        (void)AdrenoVulkanBackend::instance().present_frame(dev->current_image_index);
    }
    ctx->rax = kS_OK;
}

void d3d9_create_device(CPUContext* ctx) noexcept {
    static const ComVtableHeader kDeviceVtbl = []() {
        ComVtableHeader v{};
        v.methods[0] = com_method<&com_query_interface>();
        v.methods[1] = com_method<&com_add_ref>();
        v.methods[2] = com_method<&com_release>();
        v.methods[17] = com_method<&d3d9_device_present>();
        return v;
    }();
    static D3D9DeviceObject g_d3d9_device{&kDeviceVtbl, 1, 0, {}, {}};

    AdrenoConfig cfg{};
    cfg.width = 1920;
    cfg.height = 1080;
    cfg.target_refresh_hz = 120;
    auto& backend = AdrenoVulkanBackend::instance();
    if (backend.initialize(nullptr, cfg)) {
        (void)backend.create_tbdr_transient_target(
            cfg.width, cfg.height, VK_FORMAT_D24_UNORM_S8_UINT,
            VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT,
            g_d3d9_device.depth_gmem);
        (void)backend.create_uma_buffer(
            4ULL * 1024ULL * 1024ULL,
            VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
            g_d3d9_device.dynamic_vb);
    }

    // Out parameter ppReturnedDeviceInterface is on stack at [rsp + 0x38] in Win64 ABI (arg 7)
    const uint64_t out_ptr_va = (ctx->rsp != 0) ? mem_read<uint64_t>(ctx->rsp + 0x38) : 0;
    if (out_ptr_va != 0) {
        mem_write<uint64_t>(out_ptr_va, reinterpret_cast<uint64_t>(&g_d3d9_device));
    }
    ctx->rax = kS_OK;
}

void d3d9_Direct3DCreate9(CPUContext* ctx) noexcept {
    static const ComVtableHeader kD3D9Vtbl = []() {
        ComVtableHeader v{};
        v.methods[0] = com_method<&com_query_interface>();
        v.methods[1] = com_method<&com_add_ref>();
        v.methods[2] = com_method<&com_release>();
        v.methods[4] = com_method<&d3d9_get_adapter_count>();
        v.methods[8] = com_method<&d3d9_get_adapter_display_mode>();
        v.methods[14] = com_method<&d3d9_get_device_caps>();
        v.methods[16] = com_method<&d3d9_create_device>();
        return v;
    }();
    static D3D9Object g_d3d9{&kD3D9Vtbl, 1};
    ctx->rax = reinterpret_cast<uint64_t>(&g_d3d9);
}

struct DXGISwapChainObject {
    const ComVtableHeader* vtbl = nullptr;
    uint32_t ref_count = 1;
};

std::atomic<bool> g_d3d11_frame_active{false};
std::atomic<bool> g_logged_d3d11_draw{false};
std::atomic<bool> g_logged_d3d11_present{false};
uint32_t g_d3d11_image_index = 0;

void report_milestone(const char* msg) noexcept {
    if (outlast_report_boot_milestone != nullptr) {
        outlast_report_boot_milestone(msg);
    }
}

void ensure_d3d11_frame_begun() noexcept {
    if (!g_d3d11_frame_active.load(std::memory_order_acquire)) {
        auto& backend = AdrenoVulkanBackend::instance();
        if (backend.is_initialized() && backend.has_swapchain() &&
            backend.begin_frame(g_d3d11_image_index)) {
            g_d3d11_frame_active.store(true, std::memory_order_release);
        }
    }
}

void d3d11_ctx_draw(CPUContext* ctx) noexcept {
    ensure_d3d11_frame_begun();
    if (!g_logged_d3d11_draw.exchange(true, std::memory_order_acq_rel)) {
        report_milestone("First D3D11 Draw");
    }
    ctx->rax = 0;
}

void dxgi_swapchain_present(CPUContext* ctx) noexcept {
    ensure_d3d11_frame_begun();
    if (g_d3d11_frame_active.exchange(false, std::memory_order_acq_rel)) {
        (void)AdrenoVulkanBackend::instance().present_frame(g_d3d11_image_index);
    }
    if (!g_logged_d3d11_present.exchange(true, std::memory_order_acq_rel)) {
        report_milestone("First D3D11 Present");
    }
    ctx->rax = kS_OK;
}

void dxgi_factory_create_swapchain(CPUContext* ctx) noexcept {
    static const ComVtableHeader kSwapChainVtbl = []() {
        ComVtableHeader v{};
        v.methods[0] = com_method<&com_query_interface>();
        v.methods[1] = com_method<&com_add_ref>();
        v.methods[2] = com_method<&com_release>();
        v.methods[8] = com_method<&dxgi_swapchain_present>();
        v.methods[9] = com_method<&stub_s_ok>();  // GetBuffer
        return v;
    }();
    static DXGISwapChainObject g_swapchain{&kSwapChainVtbl, 1};
    // IDXGIFactory::CreateSwapChain(this, pDevice, pDesc, ppSwapChain -> r9)
    if (ctx->r9 != 0) {
        mem_write<uint64_t>(ctx->r9, reinterpret_cast<uint64_t>(&g_swapchain));
    }
    ctx->rax = kS_OK;
}

void d3d11_CreateDevice(CPUContext* ctx) noexcept {
    static const ComVtableHeader kDev11Vtbl = []() {
        ComVtableHeader v{};
        v.methods[0] = com_method<&com_query_interface>();
        v.methods[1] = com_method<&com_add_ref>();
        v.methods[2] = com_method<&com_release>();
        return v;
    }();
    static const ComVtableHeader kCtx11Vtbl = []() {
        ComVtableHeader v{};
        v.methods[0] = com_method<&com_query_interface>();
        v.methods[1] = com_method<&com_add_ref>();
        v.methods[2] = com_method<&com_release>();
        v.methods[12] = com_method<&d3d11_ctx_draw>();  // DrawIndexed
        v.methods[13] = com_method<&d3d11_ctx_draw>();  // Draw
        v.methods[50] = com_method<&stub_zero>();       // ClearRenderTargetView
        v.methods[51] = com_method<&stub_zero>();       // ClearDepthStencilView
        return v;
    }();
    static D3D11DeviceObject g_dev11{&kDev11Vtbl, 1};
    static D3D11ContextObject g_ctx11{&kCtx11Vtbl, 1};

    (void)AdrenoVulkanBackend::instance().initialize(nullptr, AdrenoConfig{});
    report_milestone("D3D11CreateDevice/RHI init");

    // Win64 args: arg7=ppDevice ([rsp+0x38]), arg8=pFeatureLevel ([rsp+0x40]), arg9=ppImmediateContext ([rsp+0x48])
    if (ctx->rsp != 0) {
        const uint64_t pp_dev = mem_read<uint64_t>(ctx->rsp + 0x38);
        const uint64_t p_feat = mem_read<uint64_t>(ctx->rsp + 0x40);
        const uint64_t pp_ctx = mem_read<uint64_t>(ctx->rsp + 0x48);
        if (pp_dev != 0) {
            mem_write<uint64_t>(pp_dev, reinterpret_cast<uint64_t>(&g_dev11));
        }
        if (p_feat != 0) {
            mem_write<uint32_t>(p_feat, 0xB000U);  // D3D_FEATURE_LEVEL_11_0
        }
        if (pp_ctx != 0) {
            mem_write<uint64_t>(pp_ctx, reinterpret_cast<uint64_t>(&g_ctx11));
        }
    }
    ctx->rax = kS_OK;
}

void dxgi_CreateDXGIFactory(CPUContext* ctx) noexcept {
    static const ComVtableHeader kDxgiVtbl = []() {
        ComVtableHeader v{};
        v.methods[0] = com_method<&com_query_interface>();
        v.methods[1] = com_method<&com_add_ref>();
        v.methods[2] = com_method<&com_release>();
        v.methods[10] = com_method<&dxgi_factory_create_swapchain>();
        return v;
    }();
    static DXGIFactoryObject g_factory{&kDxgiVtbl, 1};
    if (ctx->rdx != 0) {
        mem_write<uint64_t>(ctx->rdx, reinterpret_cast<uint64_t>(&g_factory));
    }
    ctx->rax = kS_OK;
}

// D3DX9_43.DLL!D3DXMatrixInverse(D3DXMATRIX* pOut, FLOAT* pDeterminant, const D3DXMATRIX* pM)
void d3dx_MatrixInverse(CPUContext* ctx) noexcept {
    if (ctx->rcx == 0 || ctx->r8 == 0) {
        ctx->rax = 0;
        return;
    }
    const auto* m = reinterpret_cast<const float*>(mem_translate(ctx->r8));
    auto* out = reinterpret_cast<float*>(mem_translate(ctx->rcx));

    std::array<float, 16> inv{};
    inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] +
             m[9] * m[7] * m[14] + m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
    inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] -
             m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
    inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] +
             m[8] * m[7] * m[13] + m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
    inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] -
              m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9];

    inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] -
             m[9] * m[3] * m[14] - m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
    inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] +
             m[8] * m[3] * m[14] + m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
    inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] -
             m[8] * m[3] * m[13] - m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
    inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] +
              m[8] * m[2] * m[13] + m[12] * m[1] * m[10] - m[12] * m[2] * m[9];

    inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] +
             m[5] * m[3] * m[14] + m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
    inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] -
             m[4] * m[3] * m[14] - m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
    inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] +
              m[4] * m[3] * m[13] + m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
    inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] -
              m[4] * m[2] * m[13] - m[12] * m[1] * m[6] + m[12] * m[2] * m[5];

    inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] -
             m[5] * m[3] * m[10] - m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
    inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] +
             m[4] * m[3] * m[10] + m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
    inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] -
              m[4] * m[3] * m[9] - m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
    inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] +
              m[4] * m[2] * m[9] + m[8] * m[1] * m[6] - m[8] * m[2] * m[5];

    const float det = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];
    if (ctx->rdx != 0) {
        mem_write<float>(ctx->rdx, det);
    }
    if (std::fabs(det) < 1e-12f) {
        ctx->rax = 0;
        return;
    }
    const float inv_det = 1.0f / det;
    for (size_t i = 0; i < 16; ++i) {
        out[i] = inv[i] * inv_det;
    }
    ctx->rax = ctx->rcx;
}

void d3d_compiler_fail(CPUContext* ctx) noexcept {
    ctx->rax = kE_FAIL;
}

void gdi_SwapBuffers(CPUContext* ctx) noexcept {
    auto& backend = AdrenoVulkanBackend::instance();
    uint32_t img_idx = 0;
    if (backend.is_initialized() && backend.begin_frame(img_idx)) {
        (void)backend.present_frame(img_idx);
    }
    ctx->rax = 1;
}

void gdi_GetTextExtentPoint32W(CPUContext* ctx) noexcept {
    if (ctx->r9 != 0) {
        const uint32_t len = static_cast<uint32_t>(ctx->r8);
        mem_write<int32_t>(ctx->r9 + 0, static_cast<int32_t>(len * 8U));
        mem_write<int32_t>(ctx->r9 + 4, 16);
    }
    ctx->rax = 1;
}

void gdi_handle_stub(CPUContext* ctx) noexcept {
    ctx->rax = 0x1001ULL;
}

void d3d_perf_end_event(CPUContext* ctx) noexcept {
    ctx->rax = 0;
}

void d3d_compile_stub(CPUContext* ctx) noexcept {
    (void)ctx;
    ctx->rax = kE_INVALIDARG;
}

}  // namespace

void register_graphics_vulkan_shims() {
    // D3D9.DLL (4)
    register_shim("D3D9.DLL", "Direct3DCreate9", &d3d9_Direct3DCreate9);
    register_shim("D3D9.DLL", "D3DPERF_BeginEvent", &stub_zero);
    register_shim("D3D9.DLL", "D3DPERF_EndEvent", &d3d_perf_end_event);
    register_shim("D3D9.DLL", "D3DPERF_SetOptions", &stub_zero);

    // D3D11.DLL (1) & DXGI.DLL (1)
    register_shim("D3D11.DLL", "D3D11CreateDevice", &d3d11_CreateDevice);
    register_shim("DXGI.DLL", "CreateDXGIFactory", &dxgi_CreateDXGIFactory);

    // D3DCOMPILER_43.DLL (3)
    register_shim("D3DCOMPILER_43.DLL", "D3DReflect", &d3d_compiler_fail);
    register_shim("D3DCOMPILER_43.DLL", "D3DPreprocess", &d3d_compiler_fail);
    register_shim("D3DCOMPILER_43.DLL", "D3DCompile", &d3d_compile_stub);

    // D3DX9_43.DLL (6) & D3DX11_43.DLL (1)
    register_shim("D3DX9_43.DLL", "D3DXCompileShader", &d3d_compiler_fail);
    register_shim("D3DX9_43.DLL", "D3DXCheckVersion", &stub_one);
    register_shim("D3DX9_43.DLL", "D3DXPreprocessShader", &d3d_compiler_fail);
    register_shim("D3DX9_43.DLL", "D3DXDisassembleShader", &d3d_compiler_fail);
    register_shim("D3DX9_43.DLL", "D3DXMatrixInverse", &d3dx_MatrixInverse);
    register_shim("D3DX9_43.DLL", "D3DXDebugMute", &stub_zero);
    register_shim("D3DX11_43.DLL", "D3DX11CheckVersion", &stub_one);

    // GDI32.DLL (18)
    register_shim("GDI32.DLL", "ChoosePixelFormat", &stub_one);
    register_shim("GDI32.DLL", "SetPixelFormat", &stub_one);
    register_shim("GDI32.DLL", "SwapBuffers", &gdi_SwapBuffers);
    register_shim("GDI32.DLL", "GetTextExtentPoint32W", &gdi_GetTextExtentPoint32W);

    static constexpr const char* kGdiHandleFuncs[] = {
        "CreateDCA", "CreateCompatibleDC", "CreateCompatibleBitmap",
        "SelectObject", "GetStockObject", "CreateFontIndirectW"
    };
    for (const char* s : kGdiHandleFuncs) {
        register_shim("GDI32.DLL", s, &gdi_handle_stub);
    }

    static constexpr const char* kGdiBoolFuncs[] = {
        "DeleteDC", "DeleteObject", "GetDIBits", "TextOutW",
        "SetTextColor", "SetBkMode", "SetBkColor", "GetObjectW"
    };
    for (const char* s : kGdiBoolFuncs) {
        register_shim("GDI32.DLL", s, &stub_one);
    }
    (void)&d3d9_device_begin_scene;
    (void)&stub_s_ok;
}

}  // namespace outlast::shims::graphics
