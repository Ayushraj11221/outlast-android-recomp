#include "dxvk_adreno_backend.h"
#include "d3d9_state.h"
#include "shim_registry.h"

#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <string>
#include <utility>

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

// Per-slot call counters for IDirect3DDevice9 methods that are still stubs (dumped on a stall).
std::atomic<uint32_t> g_dev_stub_calls[128];
template <size_t I>
void stub_counted(CPUContext* ctx) noexcept {
    g_dev_stub_calls[I].fetch_add(1, std::memory_order_relaxed);
    ctx->rax = kS_OK;
}

// Minimal Win64 COM vtable layouts so lifted UE3 DirectX calls have valid vtable targets.
struct ComVtableHeader {
    uint64_t methods[128]{};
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

// Device and IDirect3D9 objects: the guest holds these pointers for the whole run.
// g_d3d9_device is declared here so every vtable method can hand it back (GetDevice).
D3D9DeviceObject g_d3d9_device{};
D3D9Object g_d3d9{};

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

constexpr uint64_t kD3DERR_NOTAVAILABLE = 0x8876086AULL;
constexpr uint64_t kD3DERR_INVALIDCALL = 0x8876086CULL;

// IDirect3D9::CheckDeviceFormat(adapter, devType, adapterFmt, usage, resType, checkFmt).
// Everything is reported as supported for now (DXVK on Turnip supports all the formats UE3 asks for,
// including A16B16G16R16F blending). Requested formats are traced so we can see what the game probes.
void d3d9_check_device_format(CPUContext* ctx) noexcept {
    static std::atomic<int> logged{0};
    if (logged.fetch_add(1, std::memory_order_relaxed) < 60) {
        char line[120];
        std::snprintf(line, sizeof(line), "usage=0x%x restype=%u format=%u",
                      static_cast<unsigned>(mem_read<uint32_t>(ctx->rsp + 0x28)),
                      static_cast<unsigned>(mem_read<uint32_t>(ctx->rsp + 0x30)),
                      static_cast<unsigned>(mem_read<uint32_t>(ctx->rsp + 0x38)));
        trace_shim_msg("D3D9.CheckDeviceFormat", line);
    }
    ctx->rax = kS_OK;
}

void d3d9_check_multisample(CPUContext* ctx) noexcept {  // MSAA stays off
    const uint32_t ms_type = mem_read<uint32_t>(ctx->rsp + 0x30);
    const uint64_t quality_va = mem_read<uint64_t>(ctx->rsp + 0x38);
    if (ms_type > 1) {
        ctx->rax = kD3DERR_NOTAVAILABLE;
        return;
    }
    if (quality_va != 0) mem_write<uint32_t>(quality_va, 1);
    ctx->rax = kS_OK;
}

void d3d9_get_adapter_mode_count(CPUContext* ctx) noexcept { ctx->rax = 1; }

void d3d9_enum_adapter_modes(CPUContext* ctx) noexcept {  // (adapter, format, modeIndex, pMode)
    if (static_cast<uint32_t>(ctx->r9) != 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    const uint64_t out = mem_read<uint64_t>(ctx->rsp + 0x28);
    if (out != 0) {
        mem_write<uint32_t>(out + 0, 1920);
        mem_write<uint32_t>(out + 4, 1080);
        mem_write<uint32_t>(out + 8, 120);
        mem_write<uint32_t>(out + 12, 22);
    }
    ctx->rax = kS_OK;
}

void d3d9_get_adapter_identifier(CPUContext* ctx) noexcept {  // (adapter, flags, pIdentifier)
    if (ctx->r9 != 0) {
        uint8_t* id = mem_translate(ctx->r9);
        std::memset(id, 0, 1104);
        std::strcpy(reinterpret_cast<char*>(id), "vulkan");                       // Driver
        std::strcpy(reinterpret_cast<char*>(id + 512), "Adreno (TM) 810");        // Description
        std::strcpy(reinterpret_cast<char*>(id + 1024), "\\\\.\\DISPLAY1");  // DeviceName
        const uint32_t vendor = 0x5143, device = 0x0810, subsys = 0, rev = 1, whql = 1;
        std::memcpy(id + 1064, &vendor, 4);
        std::memcpy(id + 1068, &device, 4);
        std::memcpy(id + 1072, &subsys, 4);
        std::memcpy(id + 1076, &rev, 4);
        std::memcpy(id + 1096, &whql, 4);
    }
    ctx->rax = kS_OK;
}

void d3d9_get_adapter_monitor(CPUContext* ctx) noexcept { ctx->rax = 1; }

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
        // Capability bitmasks: advertise "everything supported" (a real Adreno/DXVK stack does).
        mem_write<uint32_t>(ctx->r9 + 0, 1);  // DeviceType = D3DDEVTYPE_HAL
        for (uint64_t off = 8; off <= 84; off += 4) mem_write<uint32_t>(ctx->r9 + off, 0xFFFFFFFFU);
        mem_write<uint32_t>(ctx->r9 + 104, 4096);          // MaxTextureAspectRatio
        mem_write<uint32_t>(ctx->r9 + 108, 16);            // MaxAnisotropy
        mem_write<uint32_t>(ctx->r9 + 112, 0x501502F9U);   // MaxVertexW (1e10f)
        mem_write<uint32_t>(ctx->r9 + 136, 0xFFU);         // StencilCaps
        mem_write<uint32_t>(ctx->r9 + 140, 0xFFFFFFFFU);   // FVFCaps
        mem_write<uint32_t>(ctx->r9 + 144, 0xFFFFFFFFU);   // TextureOpCaps
        mem_write<uint32_t>(ctx->r9 + 148, 8);             // MaxTextureBlendStages
        mem_write<uint32_t>(ctx->r9 + 176, 0x43800000U);   // MaxPointSize (256.0f)
        mem_write<uint32_t>(ctx->r9 + 180, 0x00FFFFFFU);   // MaxPrimitiveCount
        mem_write<uint32_t>(ctx->r9 + 184, 0x00FFFFFFU);   // MaxVertexIndex
        mem_write<uint32_t>(ctx->r9 + 192, 508);           // MaxStreamStride
        // D3DCAPS9 fields the engine needs to accept the adapter.
        mem_write<uint32_t>(ctx->r9 + 88, 4096);          // MaxTextureWidth
        mem_write<uint32_t>(ctx->r9 + 92, 4096);          // MaxTextureHeight
        mem_write<uint32_t>(ctx->r9 + 152, 8);            // MaxSimultaneousTextures
        mem_write<uint32_t>(ctx->r9 + 188, 16);           // MaxStreams
        mem_write<uint32_t>(ctx->r9 + 196, 0xFFFE0300U);  // VertexShaderVersion 3.0
        mem_write<uint32_t>(ctx->r9 + 200, 256);          // MaxVertexShaderConst
        mem_write<uint32_t>(ctx->r9 + 204, 0xFFFF0300U);  // PixelShaderVersion 3.0
        mem_write<uint32_t>(ctx->r9 + 156, 0xFFU);        // VertexProcessingCaps
        mem_write<uint32_t>(ctx->r9 + 160, 8);            // MaxActiveLights
        mem_write<uint32_t>(ctx->r9 + 164, 6);            // MaxUserClipPlanes
        mem_write<uint32_t>(ctx->r9 + 168, 4);            // MaxVertexBlendMatrices
        mem_write<uint32_t>(ctx->r9 + 236, 0x3FFU);       // DeclTypes: UBYTE4..FLOAT16_4 (the engine builds its vertex-format table from this)
        mem_write<uint32_t>(ctx->r9 + 240, 4);            // NumSimultaneousRTs
        mem_write<uint32_t>(ctx->r9 + 244, 0x3F00U);      // StretchRectFilterCaps
        mem_write<uint32_t>(ctx->r9 + 248, 1);            // VS20Caps.Caps
        mem_write<uint32_t>(ctx->r9 + 252, 24);           // VS20Caps.DynamicFlowControlDepth
        mem_write<uint32_t>(ctx->r9 + 256, 32);           // VS20Caps.NumTemps
        mem_write<uint32_t>(ctx->r9 + 260, 4);            // VS20Caps.StaticFlowControlDepth
        mem_write<uint32_t>(ctx->r9 + 264, 0x1FU);        // PS20Caps.Caps
        mem_write<uint32_t>(ctx->r9 + 268, 24);           // PS20Caps.DynamicFlowControlDepth
        mem_write<uint32_t>(ctx->r9 + 272, 32);           // PS20Caps.NumTemps
        mem_write<uint32_t>(ctx->r9 + 276, 4);            // PS20Caps.StaticFlowControlDepth
        mem_write<uint32_t>(ctx->r9 + 280, 512);          // PS20Caps.NumInstructionSlots
        mem_write<uint32_t>(ctx->r9 + 284, 0x3F00U);      // VertexTextureFilterCaps
        mem_write<uint32_t>(ctx->r9 + 288, 65535);        // MaxVShaderInstructionsExecuted
        mem_write<uint32_t>(ctx->r9 + 292, 65535);        // MaxPShaderInstructionsExecuted
        mem_write<uint32_t>(ctx->r9 + 296, 32768);        // MaxVertexShader30InstructionSlots
        mem_write<uint32_t>(ctx->r9 + 300, 32768);        // MaxPixelShader30InstructionSlots
    }
    ctx->rax = kS_OK;
}

// Last colour the guest passed to IDirect3DDevice9::Clear, as D3DCOLOR (0xAARRGGBB).
// d3d9_device_clear() forwards it to the Vulkan backend, which uses it as the present clear.
std::atomic<uint32_t> g_d3d9_clear_color{0xFF000000U};

void d3d9_device_begin_scene(CPUContext* ctx) noexcept {
    auto* dev = reinterpret_cast<D3D9DeviceObject*>(mem_translate(ctx->rcx));
    (void)dev;  // image acquire now happens inside Present (present_next)
    ctx->rax = kS_OK;
}

void d3d9_device_end_scene(CPUContext* ctx) noexcept {
    ctx->rax = kS_OK;
}

// IDirect3DDevice9::Clear(this, Count, pRects, Flags, Color, Z, Stencil).
// Win64: Color is the 5th argument, so it sits at [rsp + 0x28].
void d3d9_device_clear(CPUContext* ctx) noexcept {
    const uint32_t color = (ctx->rsp != 0) ? mem_read<uint32_t>(ctx->rsp + 0x28) : 0U;
    g_d3d9_clear_color.store(color, std::memory_order_relaxed);
    AdrenoVulkanBackend::instance().set_clear_color(color);
    static std::atomic<int> logged{0};
    if (logged.fetch_add(1, std::memory_order_relaxed) < 5) {
        char line[112];
        std::snprintf(line, sizeof(line), "color=0x%08x a=%u r=%u g=%u b=%u",
                      static_cast<unsigned>(color),
                      static_cast<unsigned>((color >> 24) & 0xFFU),
                      static_cast<unsigned>((color >> 16) & 0xFFU),
                      static_cast<unsigned>((color >> 8) & 0xFFU),
                      static_cast<unsigned>(color & 0xFFU));
        trace_shim_msg("D3D9.Clear", line);
    }
    ctx->rax = kS_OK;
}

// Shared by IDirect3DDevice9::Present and IDirect3DSwapChain9::Present.
void d3d9_dev_present_impl(uint32_t image_index) noexcept {
    (void)AdrenoVulkanBackend::instance().present_next();
    static std::atomic<int> logged{0};
    if (logged.fetch_add(1, std::memory_order_relaxed) < 5) {
        char line[112];
        std::snprintf(line, sizeof(line), "image=%u clear=0x%08x", image_index,
                      static_cast<unsigned>(g_d3d9_clear_color.load(std::memory_order_relaxed)));
        trace_shim_msg("D3D9.Present", line);
    }
}

void d3d9_device_present(CPUContext* ctx) noexcept {
    auto* dev = reinterpret_cast<D3D9DeviceObject*>(mem_translate(ctx->rcx));
    d3d9_dev_present_impl((dev != nullptr) ? dev->current_image_index : 0U);
    ctx->rax = kS_OK;
}

// ---------------------------------------------------------------------------
// Fake Direct3D9 resources.
// The guest reads a vtable pointer from object offset 0 and calls the slots
// through the dispatch table. Objects live forever: Release only drops the count.
// ---------------------------------------------------------------------------
enum ResKind : uint32_t {
    kResTexture2D = 1,
    kResCubeTexture = 2,
    kResVolumeTexture = 3,
    kResVertexBuffer = 4,
    kResIndexBuffer = 5,
    kResSurface = 6,
    kResVertexDecl = 7,
    kResShader = 8,
    kResStateBlock = 9,
    kResQuery = 10,
    kResSwapChain = 11
};

constexpr uint32_t kMaxLevels = 16;

struct D3D9Res {
    const ComVtableHeader* vtbl = nullptr;
    uint32_t ref = 1;
    uint32_t kind = 0;
    uint32_t width = 1;
    uint32_t height = 1;
    uint32_t depth = 1;
    uint32_t levels = 1;
    uint32_t usage = 0;
    uint32_t format = 0;
    uint32_t pool = 0;
    uint32_t fvf = 0;
    uint32_t bpp = 4;       // bytes per pixel, or bytes per block for DXT
    uint32_t block_w = 1;   // 4 for block compressed formats
    uint32_t block_h = 1;
    uint8_t* data = nullptr;
    uint64_t size = 0;
    uint64_t level_offset[kMaxLevels * 6]{};  // [face * 16 + level]
    uint32_t level_pitch[kMaxLevels * 6]{};   // bytes per row
    D3D9Res* container = nullptr;
    std::vector<uint8_t> blob;
};

struct FormatInfo {
    uint32_t block_bytes;
    uint32_t block_w;
    uint32_t block_h;
};

// Win64: argument 5 and up sits above the return address that the thunk pops later.
uint64_t stack_arg(CPUContext* ctx, uint32_t index) noexcept {
    if (ctx->rsp == 0) {
        return 0;
    }
    return mem_read<uint64_t>(ctx->rsp + 0x28 + 8ULL * index);
}

D3D9Res* res_from(uint64_t va) noexcept {
    if (va == 0) {
        return nullptr;
    }
    return reinterpret_cast<D3D9Res*>(mem_translate(va));
}

uint64_t write_object(uint64_t out_va, const void* obj) noexcept {
    if (out_va != 0) {
        mem_write<uint64_t>(out_va, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(obj)));
    }
    return kS_OK;
}

FormatInfo format_info(uint32_t format) noexcept {
    switch (format) {
        case 0x31545844u:  // DXT1
        case 0x31495441u:  // ATI1
            return {8, 4, 4};
        case 0x32545844u:  // DXT2
        case 0x33545844u:  // DXT3
        case 0x34545844u:  // DXT4
        case 0x35545844u:  // DXT5
        case 0x32495441u:  // ATI2
            return {16, 4, 4};
        default:
            break;
    }
    uint32_t bytes = 4;
    switch (format) {
        case 21: case 22: case 32: case 34: case 112: case 114:
        case 75: case 77: case 71:
            bytes = 4;
            break;
        case 23: case 25: case 26: case 51: case 80: case 111:
            bytes = 2;
            break;
        case 28: case 50:
            bytes = 1;
            break;
        case 113: case 36: case 115:
            bytes = 8;
            break;
        case 116:
            bytes = 16;
            break;
        default:
            bytes = 4;
            break;
    }
    return {bytes, 1, 1};
}

uint32_t full_mip_count(uint32_t w, uint32_t h, uint32_t d) noexcept {
    uint32_t n = 1;
    while ((w > 1 || h > 1 || d > 1) && n < kMaxLevels) {
        w = (w > 1) ? w / 2 : 1;
        h = (h > 1) ? h / 2 : 1;
        d = (d > 1) ? d / 2 : 1;
        ++n;
    }
    return n;
}

uint32_t level_dim(uint32_t v, uint32_t level) noexcept {
    for (uint32_t i = 0; i < level; ++i) {
        v = (v > 1) ? v / 2 : 1;
    }
    return v ? v : 1;
}

// Fills level offsets and pitches for `faces` faces, then sets size.
void layout_levels(D3D9Res& r, uint32_t faces) noexcept {
    uint64_t offset = 0;
    for (uint32_t face = 0; face < faces; ++face) {
        uint32_t w = r.width;
        uint32_t h = r.height;
        uint32_t d = r.depth;
        for (uint32_t level = 0; level < r.levels && level < kMaxLevels; ++level) {
            uint32_t pitch = 0;
            uint32_t rows = 0;
            if (r.block_w > 1 || r.block_h > 1) {
                pitch = ((w + r.block_w - 1) / r.block_w) * r.bpp;
                rows = (h + r.block_h - 1) / r.block_h;
            } else {
                pitch = w * r.bpp;
                rows = h;
            }
            const uint32_t idx = face * kMaxLevels + level;
            r.level_offset[idx] = offset;
            r.level_pitch[idx] = pitch;
            offset += static_cast<uint64_t>(pitch) * rows * d;
            w = (w > 1) ? w / 2 : 1;
            h = (h > 1) ? h / 2 : 1;
            d = (d > 1) ? d / 2 : 1;
        }
    }
    r.size = offset;
}

// 16-byte aligned, zeroed storage. The engine writes texels straight into this
// buffer, so keep spare room in case a format width guess is too small.
void alloc_storage(D3D9Res& r) noexcept {
    r.data = nullptr;
    if (r.size == 0 || r.size > (128ULL << 20)) {
        return;
    }
    const uint64_t want = (r.size * 2ULL + 15ULL) & ~15ULL;
    void* p = std::calloc(1, static_cast<size_t>(want));
    if (p == nullptr) {
        return;
    }
    r.data = reinterpret_cast<uint8_t*>((reinterpret_cast<uintptr_t>(p) + 15U) & ~uintptr_t(15U));
}

D3D9Res* make_surface_only(uint32_t w, uint32_t h, uint32_t format, uint32_t usage) noexcept;
const ComVtableHeader* res_vtable(uint32_t kind) noexcept;

D3D9Res* make_resource(uint32_t kind, uint32_t w, uint32_t h, uint32_t d, uint32_t levels,
                       uint32_t usage, uint32_t format, uint32_t pool, uint32_t faces) noexcept {
    const FormatInfo fi = format_info(format);
    auto* r = new D3D9Res();
    r->kind = kind;
    r->vtbl = res_vtable(kind);
    r->width = (w != 0) ? w : 1;
    r->height = (h != 0) ? h : 1;
    r->depth = (d != 0) ? d : 1;
    r->levels = (levels == 0) ? full_mip_count(r->width, r->height, r->depth) : levels;
    if (r->levels > kMaxLevels) {
        r->levels = kMaxLevels;
    }
    r->usage = usage;
    r->format = format;
    r->pool = pool;
    r->bpp = fi.block_bytes;
    r->block_w = fi.block_w;
    r->block_h = fi.block_h;
    layout_levels(*r, faces);
    alloc_storage(*r);
    return r;
}

D3D9Res* make_buffer(uint32_t kind, uint32_t length, uint32_t usage, uint32_t fmt_or_fvf,
                     uint32_t pool) noexcept {
    auto* r = new D3D9Res();
    r->kind = kind;
    r->vtbl = res_vtable(kind);
    r->usage = usage;
    r->pool = pool;
    r->format = fmt_or_fvf;
    if (kind == kResVertexBuffer) {
        r->fvf = fmt_or_fvf;
    }
    r->size = length;
    r->level_pitch[0] = length;
    alloc_storage(*r);
    return r;
}

D3D9Res* make_blob(uint32_t kind) noexcept {
    auto* r = new D3D9Res();
    r->kind = kind;
    r->vtbl = res_vtable(kind);
    return r;
}

D3D9Res* make_surface_only(uint32_t w, uint32_t h, uint32_t format, uint32_t usage) noexcept {
    const FormatInfo fi = format_info(format);
    auto* r = new D3D9Res();
    r->kind = kResSurface;
    r->vtbl = res_vtable(kResSurface);
    r->width = (w != 0) ? w : 1;
    r->height = (h != 0) ? h : 1;
    r->depth = 1;
    r->levels = 1;
    r->format = format;
    r->usage = (usage != 0) ? usage : 1U;  // D3DUSAGE_RENDERTARGET
    r->pool = 0;
    r->bpp = fi.block_bytes;
    r->block_w = fi.block_w;
    r->block_h = fi.block_h;
    layout_levels(*r, 1);
    alloc_storage(*r);
    return r;
}

// A surface that aliases one face/level of a texture. It shares the texel memory.
D3D9Res* make_level_surface(D3D9Res* parent, uint32_t face, uint32_t level) noexcept {
    auto* s = new D3D9Res();
    s->kind = kResSurface;
    s->vtbl = res_vtable(kResSurface);
    s->width = level_dim(parent->width, level);
    s->height = level_dim(parent->height, level);
    s->depth = 1;
    s->levels = 1;
    s->format = parent->format;
    s->usage = parent->usage;
    s->pool = parent->pool;
    s->bpp = parent->bpp;
    s->block_w = parent->block_w;
    s->block_h = parent->block_h;
    const uint32_t idx = ((face < 6) ? face : 0) * kMaxLevels + ((level < kMaxLevels) ? level : 0);
    s->level_offset[0] = parent->level_offset[idx];
    s->level_pitch[0] = parent->level_pitch[idx];
    s->data = parent->data;
    s->size = parent->size;
    s->container = parent;
    return s;
}

// D3DLOCKED_RECT = { int32 Pitch; (4 pad); uint64 pBits }
void fill_locked_rect(D3D9Res* r, uint32_t face, uint32_t level, uint64_t locked_rect_va,
                      uint64_t rect_va) noexcept {
    if (r == nullptr || locked_rect_va == 0) {
        return;
    }
    const uint32_t idx = ((face < 6) ? face : 0) * kMaxLevels + ((level < kMaxLevels) ? level : 0);
    const int32_t pitch = static_cast<int32_t>(r->level_pitch[idx]);
    int32_t left = 0;
    int32_t top = 0;
    if (rect_va != 0) {
        left = static_cast<int32_t>(mem_read<uint32_t>(rect_va + 0));
        top = static_cast<int32_t>(mem_read<uint32_t>(rect_va + 4));
    }
    uint64_t bits = 0;
    if (r->data != nullptr) {
        const uint64_t column = (r->block_w > 1 || r->block_h > 1)
                                    ? static_cast<uint64_t>(left / static_cast<int32_t>(r->block_w)) * r->bpp
                                    : static_cast<uint64_t>(left) * r->bpp;
        bits = reinterpret_cast<uint64_t>(r->data) + r->level_offset[idx] +
               static_cast<uint64_t>(top) * static_cast<uint64_t>(pitch) + column;
    }
    mem_write<int32_t>(locked_rect_va + 0, pitch);
    mem_write<uint32_t>(locked_rect_va + 4, 0);
    mem_write<uint64_t>(locked_rect_va + 8, bits);
}

void write_surface_desc(D3D9Res* r, uint64_t desc_va, uint32_t d3d_type) noexcept {
    if (r == nullptr || desc_va == 0) {
        return;
    }
    mem_write<uint32_t>(desc_va + 0, r->format);
    mem_write<uint32_t>(desc_va + 4, d3d_type);
    mem_write<uint32_t>(desc_va + 8, r->usage);
    mem_write<uint32_t>(desc_va + 12, r->pool);
    mem_write<uint32_t>(desc_va + 16, 0);  // MultiSampleType
    mem_write<uint32_t>(desc_va + 20, 0);  // MultiSampleQuality
    mem_write<uint32_t>(desc_va + 24, r->width);
    mem_write<uint32_t>(desc_va + 28, r->height);
}

// ---- resource vtable slots -------------------------------------------------

void res_get_device(CPUContext* ctx) noexcept {
    write_object(ctx->rdx, &g_d3d9_device);
    ctx->rax = kS_OK;
}

void res_get_type(CPUContext* ctx) noexcept {
    auto* r = res_from(ctx->rcx);
    uint32_t type = 0;
    if (r != nullptr) {
        switch (r->kind) {
            case kResTexture2D: type = 3; break;      // D3DRTYPE_TEXTURE
            case kResVolumeTexture: type = 4; break;  // D3DRTYPE_VOLUMETEXTURE
            case kResCubeTexture: type = 5; break;    // D3DRTYPE_CUBETEXTURE
            case kResVertexBuffer: type = 6; break;   // D3DRTYPE_VERTEXBUFFER
            case kResIndexBuffer: type = 7; break;    // D3DRTYPE_INDEXBUFFER
            case kResSurface: type = 1; break;        // D3DRTYPE_SURFACE
            case kResSwapChain: type = 9; break;      // D3DRTYPE_SWAPCHAIN
            default: type = 0; break;
        }
    }
    ctx->rax = type;
}

void res_get_level_count(CPUContext* ctx) noexcept {
    auto* r = res_from(ctx->rcx);
    ctx->rax = (r != nullptr) ? r->levels : 0;
}

void res_get_level_desc(CPUContext* ctx) noexcept {
    auto* r = res_from(ctx->rcx);
    const uint32_t level = static_cast<uint32_t>(ctx->rdx);
    if (r != nullptr && ctx->r8 != 0) {
        D3D9Res view;
        view.format = r->format;
        view.usage = r->usage;
        view.pool = r->pool;
        view.width = level_dim(r->width, level);
        view.height = level_dim(r->height, level);
        write_surface_desc(&view, ctx->r8, (r->kind == kResCubeTexture) ? 5U : 3U);
    }
    ctx->rax = kS_OK;
}

void res_tex_get_surface(CPUContext* ctx) noexcept {
    auto* r = res_from(ctx->rcx);
    const uint32_t level = static_cast<uint32_t>(ctx->rdx);
    D3D9Res* s = (r != nullptr) ? make_level_surface(r, 0, level) : nullptr;
    write_object(ctx->r8, s);
    ctx->rax = kS_OK;
}

void res_cube_get_surface(CPUContext* ctx) noexcept {
    auto* r = res_from(ctx->rcx);
    const uint32_t face = static_cast<uint32_t>(ctx->rdx);
    const uint32_t level = static_cast<uint32_t>(ctx->r8);
    D3D9Res* s = (r != nullptr) ? make_level_surface(r, face, level) : nullptr;
    write_object(ctx->r9, s);
    ctx->rax = kS_OK;
}

void res_volume_get_level(CPUContext* ctx) noexcept {
    auto* r = res_from(ctx->rcx);
    const uint32_t level = static_cast<uint32_t>(ctx->rdx);
    D3D9Res* s = (r != nullptr) ? make_level_surface(r, 0, level) : nullptr;
    write_object(ctx->r8, s);
    ctx->rax = kS_OK;
}

void res_tex_lock_rect(CPUContext* ctx) noexcept {
    fill_locked_rect(res_from(ctx->rcx), 0, static_cast<uint32_t>(ctx->rdx), ctx->r8, ctx->r9);
    ctx->rax = kS_OK;
}

void res_cube_lock_rect(CPUContext* ctx) noexcept {
    fill_locked_rect(res_from(ctx->rcx), static_cast<uint32_t>(ctx->rdx),
                     static_cast<uint32_t>(ctx->r8), ctx->r9, stack_arg(ctx, 0));
    ctx->rax = kS_OK;
}

void res_lock_box(CPUContext* ctx) noexcept {
    auto* r = res_from(ctx->rcx);
    const uint32_t level = static_cast<uint32_t>(ctx->rdx);
    const uint64_t box_va = ctx->r8;
    if (r != nullptr && box_va != 0) {
        const uint32_t idx = (level < kMaxLevels) ? level : 0;
        const int32_t row_pitch = static_cast<int32_t>(r->level_pitch[idx]);
        const int32_t slice_pitch = row_pitch * static_cast<int32_t>(level_dim(r->height, level));
        uint64_t bits = 0;
        if (r->data != nullptr) {
            bits = reinterpret_cast<uint64_t>(r->data) + r->level_offset[idx];
        }
        mem_write<int32_t>(box_va + 0, row_pitch);
        mem_write<int32_t>(box_va + 4, slice_pitch);
        mem_write<uint64_t>(box_va + 8, bits);
    }
    ctx->rax = kS_OK;
}

void res_unlock_anything(CPUContext* ctx) noexcept { ctx->rax = kS_OK; }

void res_buffer_lock(CPUContext* ctx) noexcept {
    auto* r = res_from(ctx->rcx);
    const uint32_t offset = static_cast<uint32_t>(ctx->rdx);
    if (r != nullptr && ctx->r9 != 0) {
        const uint64_t bits = (r->data != nullptr) ? reinterpret_cast<uint64_t>(r->data) + offset : 0;
        mem_write<uint64_t>(ctx->r9, bits);
    }
    ctx->rax = kS_OK;
}

void res_buffer_get_desc(CPUContext* ctx) noexcept {
    auto* r = res_from(ctx->rcx);
    const uint64_t desc = ctx->rdx;
    if (r != nullptr && desc != 0) {
        mem_write<uint32_t>(desc + 0, r->format);
        mem_write<uint32_t>(desc + 4, (r->kind == kResVertexBuffer) ? 6U : 7U);
        mem_write<uint32_t>(desc + 8, r->usage);
        mem_write<uint32_t>(desc + 12, r->pool);
        mem_write<uint32_t>(desc + 16, static_cast<uint32_t>(r->size));
        mem_write<uint32_t>(desc + 20, r->fvf);
    }
    ctx->rax = kS_OK;
}

void res_surface_get_container(CPUContext* ctx) noexcept {
    auto* r = res_from(ctx->rcx);
    write_object(ctx->r8, (r != nullptr) ? r->container : nullptr);
    ctx->rax = kS_OK;
}

void res_surface_get_desc(CPUContext* ctx) noexcept {
    write_surface_desc(res_from(ctx->rcx), ctx->rdx, 1);  // D3DRTYPE_SURFACE
    ctx->rax = kS_OK;
}

void res_surface_lock_rect(CPUContext* ctx) noexcept {
    fill_locked_rect(res_from(ctx->rcx), 0, 0, ctx->rdx, ctx->r8);
    ctx->rax = kS_OK;
}

void res_query_get_data(CPUContext* ctx) noexcept {
    const uint64_t data = ctx->rdx;
    const uint32_t size = static_cast<uint32_t>(ctx->r8);
    if (data != 0 && size >= 4) {
        mem_write<uint32_t>(data, 1);
    }
    ctx->rax = kS_OK;
}

void res_swapchain_present(CPUContext* ctx) noexcept {
    d3d9_dev_present_impl(g_d3d9_device.current_image_index);
    ctx->rax = kS_OK;
}

void res_swapchain_get_backbuffer(CPUContext* ctx) noexcept {
    static D3D9Res* backbuffer = make_surface_only(1280, 720, 21, 1);
    write_object(ctx->r9, backbuffer);
    ctx->rax = kS_OK;
}

const ComVtableHeader* res_vtable(uint32_t kind) noexcept {
    static const ComVtableHeader kTex = []() {
        ComVtableHeader v{};
        for (auto& m : v.methods) m = com_method<&stub_s_ok>();
        v.methods[0] = com_method<&com_query_interface>();
        v.methods[1] = com_method<&com_add_ref>();
        v.methods[2] = com_method<&com_release>();
        v.methods[3] = com_method<&res_get_device>();
        v.methods[10] = com_method<&res_get_type>();
        v.methods[13] = com_method<&res_get_level_count>();
        v.methods[17] = com_method<&res_get_level_desc>();
        v.methods[18] = com_method<&res_tex_get_surface>();
        v.methods[19] = com_method<&res_tex_lock_rect>();
        v.methods[20] = com_method<&res_unlock_anything>();
        return v;
    }();
    static const ComVtableHeader kCube = []() {
        ComVtableHeader v{};
        for (auto& m : v.methods) m = com_method<&stub_s_ok>();
        v.methods[0] = com_method<&com_query_interface>();
        v.methods[1] = com_method<&com_add_ref>();
        v.methods[2] = com_method<&com_release>();
        v.methods[3] = com_method<&res_get_device>();
        v.methods[10] = com_method<&res_get_type>();
        v.methods[13] = com_method<&res_get_level_count>();
        v.methods[17] = com_method<&res_get_level_desc>();
        v.methods[18] = com_method<&res_cube_get_surface>();
        v.methods[19] = com_method<&res_cube_lock_rect>();
        v.methods[20] = com_method<&res_unlock_anything>();
        return v;
    }();
    static const ComVtableHeader kVolume = []() {
        ComVtableHeader v{};
        for (auto& m : v.methods) m = com_method<&stub_s_ok>();
        v.methods[0] = com_method<&com_query_interface>();
        v.methods[1] = com_method<&com_add_ref>();
        v.methods[2] = com_method<&com_release>();
        v.methods[3] = com_method<&res_get_device>();
        v.methods[10] = com_method<&res_get_type>();
        v.methods[13] = com_method<&res_get_level_count>();
        v.methods[17] = com_method<&res_get_level_desc>();
        v.methods[18] = com_method<&res_volume_get_level>();
        v.methods[19] = com_method<&res_lock_box>();
        v.methods[20] = com_method<&res_unlock_anything>();
        return v;
    }();
    static const ComVtableHeader kBuffer = []() {
        ComVtableHeader v{};
        for (auto& m : v.methods) m = com_method<&stub_s_ok>();
        v.methods[0] = com_method<&com_query_interface>();
        v.methods[1] = com_method<&com_add_ref>();
        v.methods[2] = com_method<&com_release>();
        v.methods[3] = com_method<&res_get_device>();
        v.methods[10] = com_method<&res_get_type>();
        v.methods[11] = com_method<&res_buffer_lock>();
        v.methods[12] = com_method<&res_unlock_anything>();
        v.methods[13] = com_method<&res_buffer_get_desc>();
        return v;
    }();
    static const ComVtableHeader kSurface = []() {
        ComVtableHeader v{};
        for (auto& m : v.methods) m = com_method<&stub_s_ok>();
        v.methods[0] = com_method<&com_query_interface>();
        v.methods[1] = com_method<&com_add_ref>();
        v.methods[2] = com_method<&com_release>();
        v.methods[3] = com_method<&res_get_device>();
        v.methods[10] = com_method<&res_get_type>();
        v.methods[11] = com_method<&res_surface_get_container>();
        v.methods[12] = com_method<&res_surface_get_desc>();
        v.methods[13] = com_method<&res_surface_lock_rect>();
        v.methods[14] = com_method<&res_unlock_anything>();
        return v;
    }();
    static const ComVtableHeader kBlob = []() {
        ComVtableHeader v{};
        for (auto& m : v.methods) m = com_method<&stub_s_ok>();
        v.methods[0] = com_method<&com_query_interface>();
        v.methods[1] = com_method<&com_add_ref>();
        v.methods[2] = com_method<&com_release>();
        v.methods[3] = com_method<&res_get_device>();
        return v;
    }();
    static const ComVtableHeader kQuery = []() {
        ComVtableHeader v{};
        for (auto& m : v.methods) m = com_method<&stub_s_ok>();
        v.methods[0] = com_method<&com_query_interface>();
        v.methods[1] = com_method<&com_add_ref>();
        v.methods[2] = com_method<&com_release>();
        v.methods[3] = com_method<&res_get_device>();
        v.methods[7] = com_method<&res_query_get_data>();
        return v;
    }();
    static const ComVtableHeader kSwapChain = []() {
        ComVtableHeader v{};
        for (auto& m : v.methods) m = com_method<&stub_s_ok>();
        v.methods[0] = com_method<&com_query_interface>();
        v.methods[1] = com_method<&com_add_ref>();
        v.methods[2] = com_method<&com_release>();
        v.methods[3] = com_method<&res_swapchain_present>();
        v.methods[5] = com_method<&res_swapchain_get_backbuffer>();
        return v;
    }();

    switch (kind) {
        case kResTexture2D: return &kTex;
        case kResCubeTexture: return &kCube;
        case kResVolumeTexture: return &kVolume;
        case kResVertexBuffer:
        case kResIndexBuffer: return &kBuffer;
        case kResSurface: return &kSurface;
        case kResQuery: return &kQuery;
        case kResSwapChain: return &kSwapChain;
        default: return &kBlob;
    }
}

void trace_d3d9_create(const char* what, uint32_t w, uint32_t h, uint32_t format, uint64_t size) noexcept {
    static std::atomic<int> logged{0};
    if (logged.fetch_add(1, std::memory_order_relaxed) >= 30) {
        return;
    }
    char line[160];
    std::snprintf(line, sizeof(line), "%s w=%u h=%u fmt=%u size=%llu", what, w, h, format,
                  static_cast<unsigned long long>(size));
    trace_shim_msg("D3D9.Create", line);
}

// ---- IDirect3DDevice9 Create*/Get* methods --------------------------------

void d3d9_dev_get_direct3d(CPUContext* ctx) noexcept {
    write_object(ctx->rdx, &g_d3d9);
    ctx->rax = kS_OK;
}

void d3d9_dev_create_additional_swapchain(CPUContext* ctx) noexcept {
    static D3D9Res* swapchain = make_blob(kResSwapChain);
    write_object(ctx->r8, swapchain);
    ctx->rax = kS_OK;
}

void d3d9_dev_get_swapchain(CPUContext* ctx) noexcept {
    static D3D9Res* swapchain = make_blob(kResSwapChain);
    write_object(ctx->r8, swapchain);
    ctx->rax = kS_OK;
}

void d3d9_dev_get_backbuffer(CPUContext* ctx) noexcept {
    static D3D9Res* backbuffer = make_surface_only(1280, 720, 21, 1);
    write_object(stack_arg(ctx, 0), backbuffer);
    ctx->rax = kS_OK;
}

void d3d9_dev_create_texture(CPUContext* ctx) noexcept {
    const uint32_t w = static_cast<uint32_t>(ctx->rdx);
    const uint32_t h = static_cast<uint32_t>(ctx->r8);
    const uint32_t levels = static_cast<uint32_t>(ctx->r9);
    const uint32_t usage = static_cast<uint32_t>(stack_arg(ctx, 0));
    const uint32_t format = static_cast<uint32_t>(stack_arg(ctx, 1));
    const uint32_t pool = static_cast<uint32_t>(stack_arg(ctx, 2));
    const uint64_t out = stack_arg(ctx, 3);
    D3D9Res* r = make_resource(kResTexture2D, w, h, 1, levels, usage, format, pool, 1);
    trace_d3d9_create("CreateTexture", w, h, format, (r != nullptr) ? r->size : 0);
    write_object(out, r);
    ctx->rax = kS_OK;
}

void d3d9_dev_create_volume_texture(CPUContext* ctx) noexcept {
    const uint32_t w = static_cast<uint32_t>(ctx->rdx);
    const uint32_t h = static_cast<uint32_t>(ctx->r8);
    const uint32_t d = static_cast<uint32_t>(ctx->r9);
    const uint32_t levels = static_cast<uint32_t>(stack_arg(ctx, 0));
    const uint32_t usage = static_cast<uint32_t>(stack_arg(ctx, 1));
    const uint32_t format = static_cast<uint32_t>(stack_arg(ctx, 2));
    const uint32_t pool = static_cast<uint32_t>(stack_arg(ctx, 3));
    const uint64_t out = stack_arg(ctx, 4);
    D3D9Res* r = make_resource(kResVolumeTexture, w, h, d, levels, usage, format, pool, 1);
    trace_d3d9_create("CreateVolumeTexture", w, h, format, (r != nullptr) ? r->size : 0);
    write_object(out, r);
    ctx->rax = kS_OK;
}

void d3d9_dev_create_cube_texture(CPUContext* ctx) noexcept {
    const uint32_t edge = static_cast<uint32_t>(ctx->rdx);
    const uint32_t levels = static_cast<uint32_t>(ctx->r8);
    const uint32_t usage = static_cast<uint32_t>(ctx->r9);
    const uint32_t format = static_cast<uint32_t>(stack_arg(ctx, 0));
    const uint32_t pool = static_cast<uint32_t>(stack_arg(ctx, 1));
    const uint64_t out = stack_arg(ctx, 2);
    D3D9Res* r = make_resource(kResCubeTexture, edge, edge, 1, levels, usage, format, pool, 6);
    trace_d3d9_create("CreateCubeTexture", edge, edge, format, (r != nullptr) ? r->size : 0);
    write_object(out, r);
    ctx->rax = kS_OK;
}

void d3d9_dev_create_vertex_buffer(CPUContext* ctx) noexcept {
    const uint32_t length = static_cast<uint32_t>(ctx->rdx);
    const uint32_t usage = static_cast<uint32_t>(ctx->r8);
    const uint32_t fvf = static_cast<uint32_t>(ctx->r9);
    const uint32_t pool = static_cast<uint32_t>(stack_arg(ctx, 0));
    const uint64_t out = stack_arg(ctx, 1);
    D3D9Res* r = make_buffer(kResVertexBuffer, length, usage, fvf, pool);
    trace_d3d9_create("CreateVertexBuffer", length, 1, fvf, (r != nullptr) ? r->size : 0);
    write_object(out, r);
    ctx->rax = kS_OK;
}

void d3d9_dev_create_index_buffer(CPUContext* ctx) noexcept {
    const uint32_t length = static_cast<uint32_t>(ctx->rdx);
    const uint32_t usage = static_cast<uint32_t>(ctx->r8);
    const uint32_t format = static_cast<uint32_t>(ctx->r9);
    const uint32_t pool = static_cast<uint32_t>(stack_arg(ctx, 0));
    const uint64_t out = stack_arg(ctx, 1);
    D3D9Res* r = make_buffer(kResIndexBuffer, length, usage, format, pool);
    trace_d3d9_create("CreateIndexBuffer", length, 1, format, (r != nullptr) ? r->size : 0);
    write_object(out, r);
    ctx->rax = kS_OK;
}

void d3d9_dev_create_render_target(CPUContext* ctx) noexcept {
    const uint32_t w = static_cast<uint32_t>(ctx->rdx);
    const uint32_t h = static_cast<uint32_t>(ctx->r8);
    const uint32_t format = static_cast<uint32_t>(ctx->r9);
    const uint64_t out = stack_arg(ctx, 3);
    D3D9Res* r = make_surface_only(w, h, format, 1);
    trace_d3d9_create("CreateRenderTarget", w, h, format, (r != nullptr) ? r->size : 0);
    write_object(out, r);
    ctx->rax = kS_OK;
}

void d3d9_dev_create_depth_stencil(CPUContext* ctx) noexcept {
    const uint32_t w = static_cast<uint32_t>(ctx->rdx);
    const uint32_t h = static_cast<uint32_t>(ctx->r8);
    const uint32_t format = static_cast<uint32_t>(ctx->r9);
    const uint64_t out = stack_arg(ctx, 3);
    D3D9Res* r = make_surface_only(w, h, format, 2);  // D3DUSAGE_DEPTHSTENCIL
    trace_d3d9_create("CreateDepthStencilSurface", w, h, format, (r != nullptr) ? r->size : 0);
    write_object(out, r);
    ctx->rax = kS_OK;
}

void d3d9_dev_create_offscreen_surface(CPUContext* ctx) noexcept {
    const uint32_t w = static_cast<uint32_t>(ctx->rdx);
    const uint32_t h = static_cast<uint32_t>(ctx->r8);
    const uint32_t format = static_cast<uint32_t>(ctx->r9);
    const uint64_t out = stack_arg(ctx, 1);
    D3D9Res* r = make_surface_only(w, h, format, 0);
    trace_d3d9_create("CreateOffscreenPlainSurface", w, h, format, (r != nullptr) ? r->size : 0);
    write_object(out, r);
    ctx->rax = kS_OK;
}

D3D9Res*& current_render_target() noexcept {
    static D3D9Res* rt = make_surface_only(1280, 720, 21, 1);  // A8R8G8B8
    return rt;
}

D3D9Res*& current_depth_stencil() noexcept {
    static D3D9Res* zs = make_surface_only(1280, 720, 75, 2);  // D24S8
    return zs;
}

void d3d9_dev_set_render_target(CPUContext* ctx) noexcept {
    auto* r = res_from(ctx->r8);
    if (r != nullptr) {
        current_render_target() = r;
    }
    ctx->rax = kS_OK;
}

void d3d9_dev_get_render_target(CPUContext* ctx) noexcept {
    write_object(ctx->r8, current_render_target());
    ctx->rax = kS_OK;
}

void d3d9_dev_set_depth_stencil(CPUContext* ctx) noexcept {
    auto* r = res_from(ctx->rdx);
    if (r != nullptr) {
        current_depth_stencil() = r;
    }
    ctx->rax = kS_OK;
}

void d3d9_dev_get_depth_stencil(CPUContext* ctx) noexcept {
    write_object(ctx->rdx, current_depth_stencil());
    ctx->rax = kS_OK;
}

void d3d9_dev_create_state_block(CPUContext* ctx) noexcept {
    write_object(ctx->r8, make_blob(kResStateBlock));
    ctx->rax = kS_OK;
}

void d3d9_dev_end_state_block(CPUContext* ctx) noexcept {
    write_object(ctx->rdx, make_blob(kResStateBlock));
    ctx->rax = kS_OK;
}

// D3DVERTEXELEMENT9 is 8 bytes; the list ends with an element whose Stream is 0xFF.
void d3d9_dev_create_vertex_declaration(CPUContext* ctx) noexcept {
    D3D9Res* r = make_blob(kResVertexDecl);
    const auto* elements = reinterpret_cast<const uint8_t*>(mem_translate(ctx->rdx));
    if (elements != nullptr) {
        for (uint32_t i = 0; i < 256; ++i) {
            const uint8_t* element = elements + i * 8;
            r->blob.insert(r->blob.end(), element, element + 8);
            uint16_t stream = 0;
            std::memcpy(&stream, element, sizeof(stream));
            if (stream == 0x00FF) {
                break;
            }
        }
    }
    trace_d3d9_create("CreateVertexDeclaration", 0, 0, 0, r->blob.size());
    write_object(ctx->r8, r);
    ctx->rax = kS_OK;
}

// Copies the shader bytecode up to and including the DWORD 0x0000FFFF end token.
void d3d9_dev_create_shader(CPUContext* ctx, const char* what) noexcept {
    D3D9Res* r = make_blob(kResShader);
    const auto* code = reinterpret_cast<const uint32_t*>(mem_translate(ctx->rdx));
    if (code != nullptr) {
        for (uint32_t i = 0; i < 256u * 1024u; ++i) {
            const uint32_t dword = code[i];
            const auto* bytes = reinterpret_cast<const uint8_t*>(&dword);
            r->blob.insert(r->blob.end(), bytes, bytes + 4);
            if (dword == 0x0000FFFFu) {
                break;
            }
        }
    }
    trace_d3d9_create(what, 0, 0, 0, r->blob.size());
    write_object(ctx->r8, r);
    ctx->rax = kS_OK;
}

void d3d9_dev_create_vertex_shader(CPUContext* ctx) noexcept {
    d3d9_dev_create_shader(ctx, "CreateVertexShader");
}

void d3d9_dev_create_pixel_shader(CPUContext* ctx) noexcept {
    d3d9_dev_create_shader(ctx, "CreatePixelShader");
}

void d3d9_dev_create_query(CPUContext* ctx) noexcept {
    write_object(ctx->r8, make_blob(kResQuery));
    ctx->rax = kS_OK;
}

void d3d9_create_device(CPUContext* ctx) noexcept {
    static const ComVtableHeader kDeviceVtbl = []() {
        ComVtableHeader v{};
        [&]<size_t... Is>(std::index_sequence<Is...>) {
            ((v.methods[Is] = com_method<&stub_counted<Is>>()), ...);  // unimplemented methods succeed
        }(std::make_index_sequence<128>{});
        v.methods[0] = com_method<&com_query_interface>();
        v.methods[1] = com_method<&com_add_ref>();
        v.methods[2] = com_method<&com_release>();
        v.methods[6] = com_method<&d3d9_dev_get_direct3d>();
        v.methods[13] = com_method<&d3d9_dev_create_additional_swapchain>();
        v.methods[14] = com_method<&d3d9_dev_get_swapchain>();
        v.methods[17] = com_method<&d3d9_device_present>();
        v.methods[18] = com_method<&d3d9_dev_get_backbuffer>();
        v.methods[23] = com_method<&d3d9_dev_create_texture>();
        v.methods[24] = com_method<&d3d9_dev_create_volume_texture>();
        v.methods[25] = com_method<&d3d9_dev_create_cube_texture>();
        v.methods[26] = com_method<&d3d9_dev_create_vertex_buffer>();
        v.methods[27] = com_method<&d3d9_dev_create_index_buffer>();
        v.methods[28] = com_method<&d3d9_dev_create_render_target>();
        v.methods[29] = com_method<&d3d9_dev_create_depth_stencil>();
        v.methods[36] = com_method<&d3d9_dev_create_offscreen_surface>();
        v.methods[37] = com_method<&d3d9_dev_set_render_target>();
        v.methods[38] = com_method<&d3d9_dev_get_render_target>();
        v.methods[39] = com_method<&d3d9_dev_set_depth_stencil>();
        v.methods[40] = com_method<&d3d9_dev_get_depth_stencil>();
        v.methods[41] = com_method<&d3d9_device_begin_scene>();
        v.methods[42] = com_method<&d3d9_device_end_scene>();
        v.methods[43] = com_method<&d3d9_device_clear>();
        v.methods[59] = com_method<&d3d9_dev_create_state_block>();
        v.methods[61] = com_method<&d3d9_dev_end_state_block>();
        v.methods[86] = com_method<&d3d9_dev_create_vertex_declaration>();
        v.methods[91] = com_method<&d3d9_dev_create_vertex_shader>();
        v.methods[106] = com_method<&d3d9_dev_create_pixel_shader>();
        v.methods[118] = com_method<&d3d9_dev_create_query>();
        // Stateful methods: shims/d3d9_state.cpp remembers Set* values and answers Get*.
        using namespace outlast::shims::d3d9;
        v.methods[3] = com_method<&device_test_cooperative_level>();
        v.methods[4] = com_method<&device_get_available_texture_mem>();
        v.methods[5] = com_method<&device_evict_managed_resources>();
        v.methods[8] = com_method<&device_get_display_mode>();
        v.methods[10] = com_method<&device_set_cursor_properties>();
        v.methods[11] = com_method<&device_set_cursor_position>();
        v.methods[12] = com_method<&device_show_cursor>();
        v.methods[20] = com_method<&device_set_dialog_box_mode>();
        v.methods[44] = com_method<&device_set_transform>();
        v.methods[45] = com_method<&device_get_transform>();
        v.methods[46] = com_method<&device_multiply_transform>();
        v.methods[47] = com_method<&device_set_viewport>();
        v.methods[48] = com_method<&device_get_viewport>();
        v.methods[49] = com_method<&device_set_material>();
        v.methods[50] = com_method<&device_get_material>();
        v.methods[51] = com_method<&device_set_light>();
        v.methods[52] = com_method<&device_get_light>();
        v.methods[53] = com_method<&device_light_enable>();
        v.methods[54] = com_method<&device_get_light_enable>();
        v.methods[55] = com_method<&device_set_clip_plane>();
        v.methods[56] = com_method<&device_get_clip_plane>();
        v.methods[57] = com_method<&device_set_render_state>();
        v.methods[58] = com_method<&device_get_render_state>();
        v.methods[59] = com_method<&device_create_state_block>();
        v.methods[60] = com_method<&device_begin_state_block>();
        v.methods[61] = com_method<&device_end_state_block>();
        v.methods[62] = com_method<&device_set_clip_status>();
        v.methods[63] = com_method<&device_get_clip_status>();
        v.methods[64] = com_method<&device_get_texture>();
        v.methods[65] = com_method<&device_set_texture>();
        v.methods[66] = com_method<&device_get_texture_stage_state>();
        v.methods[67] = com_method<&device_set_texture_stage_state>();
        v.methods[68] = com_method<&device_get_sampler_state>();
        v.methods[69] = com_method<&device_set_sampler_state>();
        v.methods[70] = com_method<&device_validate_device>();
        v.methods[75] = com_method<&device_set_scissor_rect>();
        v.methods[76] = com_method<&device_get_scissor_rect>();
        v.methods[77] = com_method<&device_set_software_vertex_processing>();
        v.methods[78] = com_method<&device_get_software_vertex_processing>();
        v.methods[79] = com_method<&device_set_npatch_mode>();
        v.methods[80] = com_method<&device_get_npatch_mode>();
        v.methods[87] = com_method<&device_set_vertex_declaration>();
        v.methods[88] = com_method<&device_get_vertex_declaration>();
        v.methods[89] = com_method<&device_set_fvf>();
        v.methods[90] = com_method<&device_get_fvf>();
        v.methods[92] = com_method<&device_set_vertex_shader>();
        v.methods[93] = com_method<&device_get_vertex_shader>();
        v.methods[94] = com_method<&device_set_vertex_shader_constant_f>();
        v.methods[95] = com_method<&device_get_vertex_shader_constant_f>();
        v.methods[96] = com_method<&device_set_vertex_shader_constant_i>();
        v.methods[97] = com_method<&device_get_vertex_shader_constant_i>();
        v.methods[98] = com_method<&device_set_vertex_shader_constant_b>();
        v.methods[99] = com_method<&device_get_vertex_shader_constant_b>();
        v.methods[100] = com_method<&device_set_stream_source>();
        v.methods[101] = com_method<&device_get_stream_source>();
        v.methods[102] = com_method<&device_set_stream_source_freq>();
        v.methods[103] = com_method<&device_get_stream_source_freq>();
        v.methods[104] = com_method<&device_set_indices>();
        v.methods[105] = com_method<&device_get_indices>();
        v.methods[107] = com_method<&device_set_pixel_shader>();
        v.methods[108] = com_method<&device_get_pixel_shader>();
        v.methods[109] = com_method<&device_set_pixel_shader_constant_f>();
        v.methods[110] = com_method<&device_get_pixel_shader_constant_f>();
        v.methods[111] = com_method<&device_set_pixel_shader_constant_i>();
        v.methods[112] = com_method<&device_get_pixel_shader_constant_i>();
        v.methods[113] = com_method<&device_set_pixel_shader_constant_b>();
        v.methods[114] = com_method<&device_get_pixel_shader_constant_b>();
        return v;
    }();
    g_d3d9_device.vtbl = &kDeviceVtbl;
    g_d3d9_device.ref_count = 1;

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
    const uint64_t dev_va = reinterpret_cast<uint64_t>(&g_d3d9_device);
    if (out_ptr_va != 0) {
        mem_write<uint64_t>(out_ptr_va, dev_va);
    }
    {
        char line[128];
        std::snprintf(line, sizeof(line), "ppDevice=0x%llx dev=0x%llx",
                      static_cast<unsigned long long>(out_ptr_va),
                      static_cast<unsigned long long>(dev_va));
        trace_shim_msg("D3D9.CreateDevice", line);
    }
    ctx->rax = kS_OK;
}

void d3d9_Direct3DCreate9(CPUContext* ctx) noexcept {
    static const ComVtableHeader kD3D9Vtbl = []() {
        ComVtableHeader v{};
        for (auto& m : v.methods) m = com_method<&stub_s_ok>();  // unimplemented methods succeed
        v.methods[0] = com_method<&com_query_interface>();
        v.methods[1] = com_method<&com_add_ref>();
        v.methods[2] = com_method<&com_release>();
        v.methods[4] = com_method<&d3d9_get_adapter_count>();
        v.methods[5] = com_method<&d3d9_get_adapter_identifier>();
        v.methods[6] = com_method<&d3d9_get_adapter_mode_count>();
        v.methods[7] = com_method<&d3d9_enum_adapter_modes>();
        v.methods[8] = com_method<&d3d9_get_adapter_display_mode>();
        v.methods[10] = com_method<&d3d9_check_device_format>();
        v.methods[11] = com_method<&d3d9_check_multisample>();
        v.methods[15] = com_method<&d3d9_get_adapter_monitor>();
        v.methods[14] = com_method<&d3d9_get_device_caps>();
        v.methods[16] = com_method<&d3d9_create_device>();
        return v;
    }();
    g_d3d9.vtbl = &kD3D9Vtbl;
    g_d3d9.ref_count = 1;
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
    // The state-block methods in d3d9_state.cpp replace these two; keep them
    // referenced so the unused-function warning stays off.
    (void)&d3d9_dev_create_state_block;
    (void)&d3d9_dev_end_state_block;
}


extern "C" void outlast_dump_d3d_calls() noexcept {
    std::string line = "[D3DSTUB]";
    for (size_t i = 0; i < 128; ++i) {
        const uint32_t n = g_dev_stub_calls[i].load(std::memory_order_relaxed);
        if (n) line += " " + std::to_string(i) + "=" + std::to_string(n);
    }
    trace_shim_msg("D3DSTUB", line);
}

}  // namespace outlast::shims::graphics
