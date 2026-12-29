// Immediate-mode Vulkan renderer for the D3D9 draw stream. See d3d9_vk_renderer.h.
//
// Overview
//  * Everything runs on the game's render thread (draw/clear/present hooks).
//  * Two command buffers per frame slot: `upload` (texture copies, executed first) and
//    `main` (render passes). Dynamic rendering + push descriptors, no render pass objects.
//  * Buffers/textures are cached per D3D9 resource pointer and re-uploaded when the
//    resource's dirty generation changes. UP data and shader constants go through a
//    per-frame ring buffer (host visible, persistently mapped).
//  * Shaders are translated SM3 -> SPIR-V on first use (sm3_spirv.cpp).
#pragma clang diagnostic ignored "-Wmissing-field-initializers"

#include "d3d9_vk_renderer.h"

#include "d3d9_recorder.h"
#include "d3d9_resources.h"
#include "d3d9_state.h"
#include "dxvk_adreno_backend.h"
#include "shim_registry.h"
#include "sm3_spirv.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdarg>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#include <atomic>
#include <unistd.h>
static std::atomic<uint64_t> g_real_presents{0};
extern "C" uint64_t outlast_real_presents() { return g_real_presents.load(std::memory_order_relaxed); }

namespace outlast::vkr {
namespace {

using outlast::gfx::AdrenoVulkanBackend;
using namespace outlast::shims;
using d3d9rec::ClearRecord;
using d3d9rec::DrawRecord;

constexpr uint32_t kFrames = 3;
constexpr VkDeviceSize kRingSize = 48ull * 1024 * 1024;
constexpr uint32_t kUboBlockBytes = 4096 + 256 + 256;
constexpr uint32_t kMaxBindings = 17;  // 16 streams + zero stream

// ---- logging ---------------------------------------------------------------------
void logf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void logf(const char* fmt, ...) {
    char buf[1400];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    trace_shim_msg("VKR", std::string(buf));
}

struct Stats {
    uint64_t draws = 0, clears = 0, presents = 0;
    uint64_t skip_no_decl = 0, skip_shader = 0, skip_pipeline = 0, skip_ring = 0, skip_vb = 0,
             skip_rt = 0, skip_topology = 0;
    uint64_t pipelines = 0, shaders = 0, tex_uploads = 0, tex_bytes = 0, tex_dummy = 0,
             buf_uploads = 0, buf_dyn_ring = 0, rt_created = 0;
} g_stats;
// Heavy one-off diagnostics (render-target dumps, per-draw traces) only run when
// /sdcard/Outlast/diag.txt exists, so normal runs measure real performance.
static bool diag_enabled() {
    static int on = -1;
    if (on < 0) on = (access("/sdcard/Outlast/diag.txt", F_OK) == 0) ? 1 : 0;
    return on == 1;
}
// Performance A/B switch: with /sdcard/Outlast/noshadow.txt the shadow-depth draws
// (square R32F targets) are dropped. Checked once at startup.
static bool shadows_disabled() {
    static int on = -1;
    if (on < 0) on = (access("/sdcard/Outlast/noshadow.txt", F_OK) == 0) ? 1 : 0;
    return on == 1;
}
// Diagnostic: with /sdcard/Outlast/whitetex.txt surface textures are plain white.
static bool white_textures() {
    static int on = -1;
    if (on < 0) on = (access("/sdcard/Outlast/whitetex.txt", F_OK) == 0) ? 1 : 0;
    return on == 1;
}
// Diagnostic: with /sdcard/Outlast/flatlight.txt the baked per-vertex light is plain grey.
static bool flat_light() {
    static int on = -1;
    if (on < 0) on = (access("/sdcard/Outlast/flatlight.txt", F_OK) == 0) ? 1 : 0;
    return on == 1;
}
// Diagnostic: with /sdcard/Outlast/flatlm.txt the two baked lightmap textures of the
// texture-lit world meshes (vs ...51ca3094, samplers s0/s1) are plain white.
static bool flat_lightmap() {
    static int on = -1;
    if (on < 0) on = (access("/sdcard/Outlast/flatlm.txt", F_OK) == 0) ? 1 : 0;
    return on == 1;
}
// The game binds UV elements that start past the end of the vertex (colour0, the lightmap
// UV, at offset 24 of a 16 byte vertex), which reads the next vertex's texture UV and smears
// the lightmap. Point such elements at the vertex's last UV channel instead.
// /sdcard/Outlast/uvraw.txt turns this off.
static bool uv_fix_enabled() {
    static int on = -1;
    if (on < 0) on = (access("/sdcard/Outlast/uvraw.txt", F_OK) == 0) ? 0 : 1;
    return on == 1;
}
// Diagnostic: with /sdcard/Outlast/flatdiff.txt non-RT, non-LUT 2D textures are plain white
// (keeps 256x16 color grading LUTs and render targets intact so the scene stays readable).
static bool flat_diffuse() {
    static int on = -1;
    if (on < 0) on = (access("/sdcard/Outlast/flatdiff.txt", F_OK) == 0) ? 1 : 0;
    return on == 1;
}
// Diagnostic: with /sdcard/Outlast/mip0.txt samplers clamp maxLod to 0 (mip level 0 only).
static bool force_mip0() {
    static int on = -1;
    if (on < 0) on = (access("/sdcard/Outlast/mip0.txt", F_OK) == 0) ? 1 : 0;
    return on == 1;
}
// Diagnostic: with /sdcard/Outlast/zless.txt widen D3DCMP_EQUAL (3) to LESSEQUAL (4).
static bool z_less_equal() {
    static int on = -1;
    if (on < 0) on = (access("/sdcard/Outlast/zless.txt", F_OK) == 0) ? 1 : 0;
    return on == 1;
}
// Diagnostic: with /sdcard/Outlast/nrmflat.txt feed neutral (128,128,255,255) for UBYTE4 tangent/normal.
static bool flat_normals() {
    static int on = -1;
    if (on < 0) on = (access("/sdcard/Outlast/nrmflat.txt", F_OK) == 0) ? 1 : 0;
    return on == 1;
}
// Diagnostic: with /sdcard/Outlast/flatcube.txt replace cubemaps (dim == 3) with dummycube.
static bool flat_cube() {
    static int on = -1;
    if (on < 0) on = (access("/sdcard/Outlast/flatcube.txt", F_OK) == 0) ? 1 : 0;
    return on == 1;
}
// Diagnostic: with /sdcard/Outlast/nobias.txt force depth_bias and slope_scale_bias to 0.
static bool no_depth_bias() {
    static int on = -1;
    if (on < 0) on = (access("/sdcard/Outlast/nobias.txt", F_OK) == 0) ? 1 : 0;
    return on == 1;
}
// Diagnostic: with /sdcard/Outlast/skipps.txt containing a hex ps hash (low 32 bits), skip those draws.
static uint32_t skip_ps_hash() {
    static int loaded = 0;
    static uint32_t val = 0;
    if (!loaded) {
        loaded = 1;
        FILE* f = std::fopen("/sdcard/Outlast/skipps.txt", "r");
        if (f != nullptr) {
            char buf[32] = {};
            if (std::fgets(buf, sizeof(buf), f) != nullptr) {
                val = static_cast<uint32_t>(std::strtoul(buf, nullptr, 16));
            }
            std::fclose(f);
        }
    }
    return val;
}
static VkFormat srgb_of(VkFormat f) {
    if (f == VK_FORMAT_R8G8B8A8_UNORM) return VK_FORMAT_R8G8B8A8_SRGB;
    if (f == VK_FORMAT_B8G8R8A8_UNORM) return VK_FORMAT_B8G8R8A8_SRGB;
    return VK_FORMAT_UNDEFINED;
}
uint64_t g_ns_draw = 0, g_ns_clear = 0, g_ns_present = 0;
uint64_t g_ns_gpuwait = 0, g_ns_pipe = 0, g_ns_readback = 0, g_n_pipe = 0, g_n_readback = 0, g_n_draws = 0;
static inline uint64_t now_ns() {
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return static_cast<uint64_t>(t.tv_sec) * 1000000000ull + static_cast<uint64_t>(t.tv_nsec);
}
struct NsAcc {
    uint64_t& acc;
    uint64_t t0 = now_ns();
    explicit NsAcc(uint64_t& a) : acc(a) {}
    ~NsAcc() { acc += now_ns() - t0; }
};

// ---- small helpers -----------------------------------------------------------------
uint64_t fnv(const void* data, size_t n, uint64_t h = 1469598103934665603ull) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}

struct FormatMap {
    VkFormat fmt = VK_FORMAT_UNDEFINED;
    VkComponentMapping swz{VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                           VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};
    bool depth = false;
    bool stencil = false;
};

constexpr uint32_t kFourccDxt1 = 0x31545844, kFourccDxt3 = 0x33545844, kFourccDxt5 = 0x35545844,
                   kFourccAti1 = 0x31495441, kFourccAti2 = 0x32495441, kFourccIntz = 0x5A544E49,
                   kFourccDf24 = 0x34324644, kFourccDf16 = 0x36314644, kFourccRawz = 0x5A574152;


// ---- resources -------------------------------------------------------------------------
struct GpuBuffer {
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    void* map = nullptr;
    VkDeviceSize size = 0;
    uint32_t gen = 0xFFFFFFFFu;
    uint64_t last_frame = 0;
    uint64_t drawn_frame = ~0ull;
    uint32_t drawn_count = 0;
    // Dynamic sub-allocation in the current frame's persistent mapped ring
    // (avoids retiring & reallocating the whole VkBuffer when updated while in flight).
    uint64_t dyn_frame = ~0ull;
    uint32_t dyn_gen = 0xFFFFFFFFu;
    VkDeviceSize dyn_off = 0;
};

struct GpuImage {
    VkImage img = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;     // sampling view (2D / cube / 3D)
    VkImageView view_srgb = VK_NULL_HANDLE;  // optional sRGB reinterpretation of an 8-bit colour texture
    VkImageView att_view = VK_NULL_HANDLE; // attachment view (level 0, layer 0)
    VkImageView att_view_srgb = VK_NULL_HANDLE;  // same, when D3DRS_SRGBWRITEENABLE is on
    uint32_t writes = 0;                   // bumped when GPU content changes
    VkFormat fmt = VK_FORMAT_UNDEFINED;
    uint32_t w = 0, h = 0, d = 1, levels = 1, layers = 1;
    uint32_t kind = 0;                     // d3d9res::Kind of the owner
    uint32_t d3d_format = 0;
    VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    bool depth = false, stencil = false, can_rt = false;
    bool decode_bc = false;  // BC source decoded to RGBA8 on CPU at upload
    uint32_t gen = 0xFFFFFFFFu;
    uint32_t cpu_gen = 0;  // last CPU-write generation uploaded
    // pending Clear (applied as loadOp CLEAR on the next pass that renders to it)
    bool pc_color = false, pc_depth = false, pc_stencil = false;
    float pc_rgba[4] = {0, 0, 0, 0};
    float pc_z = 1.0f;
    uint32_t pc_s = 0;
    uint64_t last_frame = 0;
    uint64_t drawn_frame = ~0ull;
    uint32_t drawn_count = 0;
    // Dynamic sub-allocation in the current frame's persistent mapped ring
    // (avoids retiring & reallocating the whole VkBuffer when updated while in flight).
    uint64_t dyn_frame = ~0ull;
    uint32_t dyn_gen = 0xFFFFFFFFu;
    VkDeviceSize dyn_off = 0;
};

struct Retired {
    uint64_t frame;
    VkImage img;
    VkImageView v0, v1;
    VkBuffer buf;
    VkDeviceMemory mem;
    VkImageView v2 = VK_NULL_HANDLE;
    VkImageView v3 = VK_NULL_HANDLE;
};

struct ShaderMod {
    VkShaderModule mod = VK_NULL_HANDLE;
    sm3::Result info;
    bool ok = false;
};

struct PKey {  // zero-initialised, compared bytewise
    uint64_t vs = 0, ps = 0, decl = 0;
    uint32_t stride[kMaxBindings] = {};
    uint32_t topology = 0, color_fmt = 0, depth_fmt = 0;
    uint32_t zenable = 0, zwrite = 0, zfunc = 0, cull = 0, fill = 0;
    uint32_t blend = 0, src = 0, dst = 0, op = 0, cmask = 0;
    uint32_t stencil = 0, sfail = 0, szfail = 0, spass = 0, sfunc = 0;
    uint32_t two_sided = 0, cfail = 0, czfail = 0, cpass = 0, cfunc = 0;
    uint32_t src_a = 0, dst_a = 0, op_a = 0, inst_mask = 0;
    uint32_t pad = 0;
    bool operator==(const PKey& o) const noexcept { return std::memcmp(this, &o, sizeof(PKey)) == 0; }
};

struct PKeyHash {
    size_t operator()(const PKey& k) const noexcept {
        uint64_t h = 1469598103934665603ull;
        const uint8_t* p = reinterpret_cast<const uint8_t*>(&k);
        size_t i = 0;
        for (; i + 8 <= sizeof(PKey); i += 8) {
            uint64_t w;
            std::memcpy(&w, p + i, 8);
            h ^= w;
            h *= 1099511628211ull;
        }
        for (; i < sizeof(PKey); ++i) {
            h ^= p[i];
            h *= 1099511628211ull;
        }
        return static_cast<size_t>(h);
    }
};

// ---- pixel conversion helpers -------------------------------------------------------
uint16_t rd16(const uint8_t* p) {
    uint16_t v;
    std::memcpy(&v, p, 2);
    return v;
}
uint32_t rd32(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}
void put16(uint8_t* p, uint16_t v) { std::memcpy(p, &v, 2); }
void put32(uint8_t* p, uint32_t v) { std::memcpy(p, &v, 4); }

float half_to_float(uint16_t h) {
    const uint32_t s = (static_cast<uint32_t>(h) >> 15) & 1u;
    uint32_t e = (static_cast<uint32_t>(h) >> 10) & 0x1Fu;
    uint32_t m = static_cast<uint32_t>(h) & 0x3FFu;
    uint32_t f = 0;
    if (e == 0) {
        if (m == 0) {
            f = s << 31;
        } else {
            int32_t exp = 127 - 15 + 1;
            while ((m & 0x400u) == 0) {
                m <<= 1;
                --exp;
            }
            m &= 0x3FFu;
            f = (s << 31) | (static_cast<uint32_t>(exp) << 23) | (m << 13);
        }
    } else if (e == 31) {
        f = (s << 31) | 0x7F800000u | (m << 13);
    } else {
        f = (s << 31) | ((e + 127 - 15) << 23) | (m << 13);
    }
    float out;
    std::memcpy(&out, &f, 4);
    return out;
}

uint16_t float_to_half(float v) {
    uint32_t f;
    std::memcpy(&f, &v, 4);
    const uint16_t s = static_cast<uint16_t>((f >> 16) & 0x8000u);
    const uint32_t exp8 = (f >> 23) & 0xFFu;
    uint32_t m = f & 0x7FFFFFu;
    if (exp8 == 0xFFu) return static_cast<uint16_t>(s | 0x7C00u | (m ? 1u : 0u));
    const int32_t e = static_cast<int32_t>(exp8) - 127 + 15;
    if (e <= 0) {
        if (e < -10) return s;
        m |= 0x800000u;
        m >>= static_cast<uint32_t>(14 - e);
        return static_cast<uint16_t>(s | (m >> 13));
    }
    if (e >= 31) return static_cast<uint16_t>(s | 0x7C00u);
    return static_cast<uint16_t>(s | (static_cast<uint16_t>(e) << 10) | ((m + 0x1000u) >> 13));
}

uint32_t vk_bpp(VkFormat f) {
    switch (f) {
        case VK_FORMAT_R8_UNORM: case VK_FORMAT_R8_SNORM: case VK_FORMAT_R8_UINT:
            return 1;
        case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R8G8_SNORM:
        case VK_FORMAT_R5G6B5_UNORM_PACK16: case VK_FORMAT_A1R5G5B5_UNORM_PACK16:
        case VK_FORMAT_B4G4R4A4_UNORM_PACK16: case VK_FORMAT_R16_UNORM:
        case VK_FORMAT_R16_SNORM: case VK_FORMAT_R16_SFLOAT:
            return 2;
        case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB:
        case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB:
        case VK_FORMAT_R8G8B8A8_SNORM: case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
        case VK_FORMAT_A2R10G10B10_UNORM_PACK32: case VK_FORMAT_R16G16_UNORM:
        case VK_FORMAT_R16G16_SNORM: case VK_FORMAT_R16G16_SFLOAT:
        case VK_FORMAT_R32_SFLOAT:
            return 4;
        case VK_FORMAT_R16G16B16A16_UNORM: case VK_FORMAT_R16G16B16A16_SNORM:
        case VK_FORMAT_R16G16B16A16_SFLOAT: case VK_FORMAT_R32G32_SFLOAT:
            return 8;
        case VK_FORMAT_R32G32B32A32_SFLOAT:
            return 16;
        default:
            return 4;
    }
}

bool is_float_vk(VkFormat f) {
    switch (f) {
        case VK_FORMAT_R16_SFLOAT: case VK_FORMAT_R16G16_SFLOAT:
        case VK_FORMAT_R16G16B16A16_SFLOAT: case VK_FORMAT_R32_SFLOAT:
        case VK_FORMAT_R32G32_SFLOAT: case VK_FORMAT_R32G32B32A32_SFLOAT:
            return true;
        default:
            return false;
    }
}

// Decode one pixel from a Vulkan format into linear-ish float RGBA.
void decode_vk_pixel(const uint8_t* p, VkFormat fmt, float o[4]) {
    o[0] = o[1] = o[2] = 0.0f;
    o[3] = 1.0f;
    switch (fmt) {
        case VK_FORMAT_B8G8R8A8_UNORM:
        case VK_FORMAT_B8G8R8A8_SRGB:
            o[0] = p[2] / 255.0f; o[1] = p[1] / 255.0f; o[2] = p[0] / 255.0f; o[3] = p[3] / 255.0f;
            break;
        case VK_FORMAT_R8G8B8A8_UNORM:
        case VK_FORMAT_R8G8B8A8_SRGB:
            o[0] = p[0] / 255.0f; o[1] = p[1] / 255.0f; o[2] = p[2] / 255.0f; o[3] = p[3] / 255.0f;
            break;
        case VK_FORMAT_R8G8B8A8_SNORM: {
            const int8_t* q = reinterpret_cast<const int8_t*>(p);
            o[0] = q[0] / 127.0f; o[1] = q[1] / 127.0f; o[2] = q[2] / 127.0f; o[3] = q[3] / 127.0f;
            break;
        }
        case VK_FORMAT_R16G16B16A16_SFLOAT:
            o[0] = half_to_float(rd16(p + 0)); o[1] = half_to_float(rd16(p + 2));
            o[2] = half_to_float(rd16(p + 4)); o[3] = half_to_float(rd16(p + 6));
            break;
        case VK_FORMAT_R16G16_SFLOAT:
            o[0] = half_to_float(rd16(p + 0)); o[1] = half_to_float(rd16(p + 2));
            break;
        case VK_FORMAT_R16_SFLOAT:
            o[0] = half_to_float(rd16(p + 0));
            break;
        case VK_FORMAT_R32G32B32A32_SFLOAT:
            std::memcpy(o, p, 16);
            break;
        case VK_FORMAT_R32G32_SFLOAT: {
            float r, g;
            std::memcpy(&r, p, 4); std::memcpy(&g, p + 4, 4);
            o[0] = r; o[1] = g;
            break;
        }
        case VK_FORMAT_R32_SFLOAT: {
            float r;
            std::memcpy(&r, p, 4);
            o[0] = r;
            break;
        }
        case VK_FORMAT_R16G16B16A16_UNORM:
            o[0] = rd16(p + 0) / 65535.0f; o[1] = rd16(p + 2) / 65535.0f;
            o[2] = rd16(p + 4) / 65535.0f; o[3] = rd16(p + 6) / 65535.0f;
            break;
        case VK_FORMAT_R16G16_UNORM:
            o[0] = rd16(p + 0) / 65535.0f; o[1] = rd16(p + 2) / 65535.0f;
            break;
        case VK_FORMAT_R16_UNORM:
            o[0] = rd16(p + 0) / 65535.0f;
            break;
        case VK_FORMAT_R16G16B16A16_SNORM:
            o[0] = static_cast<int16_t>(rd16(p + 0)) / 32767.0f;
            o[1] = static_cast<int16_t>(rd16(p + 2)) / 32767.0f;
            o[2] = static_cast<int16_t>(rd16(p + 4)) / 32767.0f;
            o[3] = static_cast<int16_t>(rd16(p + 6)) / 32767.0f;
            break;
        case VK_FORMAT_R16G16_SNORM:
            o[0] = static_cast<int16_t>(rd16(p + 0)) / 32767.0f;
            o[1] = static_cast<int16_t>(rd16(p + 2)) / 32767.0f;
            break;
        case VK_FORMAT_R16_SNORM:
            o[0] = static_cast<int16_t>(rd16(p + 0)) / 32767.0f;
            break;
        case VK_FORMAT_R8_UNORM:
            o[0] = p[0] / 255.0f; o[1] = o[0]; o[2] = o[0];
            break;
        case VK_FORMAT_R8_SNORM:
            o[0] = static_cast<int8_t>(p[0]) / 127.0f; o[1] = o[0]; o[2] = o[0];
            break;
        case VK_FORMAT_R8G8_UNORM:
            o[0] = p[0] / 255.0f; o[1] = p[1] / 255.0f;
            break;
        case VK_FORMAT_R8G8_SNORM:
            o[0] = static_cast<int8_t>(p[0]) / 127.0f; o[1] = static_cast<int8_t>(p[1]) / 127.0f;
            break;
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32: {
            const uint32_t w = rd32(p);
            o[0] = (w & 0x3FFu) / 1023.0f; o[1] = ((w >> 10) & 0x3FFu) / 1023.0f;
            o[2] = ((w >> 20) & 0x3FFu) / 1023.0f; o[3] = ((w >> 30) & 3u) / 3.0f;
            break;
        }
        case VK_FORMAT_A2R10G10B10_UNORM_PACK32: {
            const uint32_t w = rd32(p);
            o[2] = (w & 0x3FFu) / 1023.0f; o[1] = ((w >> 10) & 0x3FFu) / 1023.0f;
            o[0] = ((w >> 20) & 0x3FFu) / 1023.0f; o[3] = ((w >> 30) & 3u) / 3.0f;
            break;
        }
        case VK_FORMAT_R5G6B5_UNORM_PACK16: {
            const uint32_t v = rd16(p);
            o[2] = (v & 31u) / 31.0f; o[1] = ((v >> 5) & 63u) / 63.0f; o[0] = ((v >> 11) & 31u) / 31.0f;
            break;
        }
        case VK_FORMAT_A1R5G5B5_UNORM_PACK16: {
            const uint32_t v = rd16(p);
            o[2] = (v & 31u) / 31.0f; o[1] = ((v >> 5) & 31u) / 31.0f;
            o[0] = ((v >> 10) & 31u) / 31.0f; o[3] = ((v >> 15) & 1u) ? 1.0f : 0.0f;
            break;
        }
        case VK_FORMAT_B4G4R4A4_UNORM_PACK16: {
            const uint32_t v = rd16(p);
            o[2] = (v & 15u) / 15.0f; o[1] = ((v >> 4) & 15u) / 15.0f;
            o[0] = ((v >> 8) & 15u) / 15.0f; o[3] = ((v >> 12) & 15u) / 15.0f;
            break;
        }
        default: {
            const uint32_t b = vk_bpp(fmt);
            if (b == 4) {
                o[0] = p[2] / 255.0f; o[1] = p[1] / 255.0f; o[2] = p[0] / 255.0f; o[3] = p[3] / 255.0f;
            } else if (b == 8) {
                o[0] = half_to_float(rd16(p + 0)); o[1] = half_to_float(rd16(p + 2));
                o[2] = half_to_float(rd16(p + 4)); o[3] = half_to_float(rd16(p + 6));
            } else if (b == 2) {
                const uint32_t v = rd16(p);
                o[2] = (v & 31u) / 31.0f; o[1] = ((v >> 5) & 63u) / 63.0f; o[0] = ((v >> 11) & 31u) / 31.0f;
            } else if (b == 1) {
                o[0] = o[1] = o[2] = p[0] / 255.0f;
            }
            break;
        }
    }
}

uint8_t u8c(float v) {
    if (!(v > 0.0f)) return 0;
    if (v > 1.0f) v = 1.0f;
    return static_cast<uint8_t>(v * 255.0f + 0.5f);
}

// Encode float RGBA into the memory layout of a D3DFORMAT pixel.
void encode_d3d_pixel(uint8_t* p, uint32_t fmt, const float in[4], uint32_t dbpp) {
    const float r = in[0], g = in[1], b = in[2], a = in[3];
    const uint8_t R = u8c(r), G = u8c(g), B = u8c(b), A = u8c(a);
    switch (fmt) {
        case 21: p[0] = B; p[1] = G; p[2] = R; p[3] = A; break;
        case 22: p[0] = B; p[1] = G; p[2] = R; p[3] = 255; break;
        case 32: p[0] = R; p[1] = G; p[2] = B; p[3] = A; break;
        case 33: p[0] = R; p[1] = G; p[2] = B; p[3] = 255; break;
        case 113:
            put16(p + 0, float_to_half(r)); put16(p + 2, float_to_half(g));
            put16(p + 4, float_to_half(b)); put16(p + 6, float_to_half(a));
            break;
        case 112: put16(p + 0, float_to_half(r)); put16(p + 2, float_to_half(g)); break;
        case 111: put16(p + 0, float_to_half(r)); break;
        case 114: {
            std::memcpy(p, &r, 4);
            break;
        }
        case 115: {
            std::memcpy(p + 0, &r, 4);
            std::memcpy(p + 4, &g, 4);
            break;
        }
        case 116: {
            std::memcpy(p + 0, &r, 4); std::memcpy(p + 4, &g, 4);
            std::memcpy(p + 8, &b, 4); std::memcpy(p + 12, &a, 4);
            break;
        }
        case 36:
            put16(p + 0, static_cast<uint16_t>(R * 257u)); put16(p + 2, static_cast<uint16_t>(G * 257u));
            put16(p + 4, static_cast<uint16_t>(B * 257u)); put16(p + 6, static_cast<uint16_t>(A * 257u));
            break;
        case 34:
            put16(p + 0, static_cast<uint16_t>(R * 257u)); put16(p + 2, static_cast<uint16_t>(G * 257u));
            break;
        case 81: put16(p + 0, static_cast<uint16_t>(R * 257u)); break;
        case 28: p[0] = A; break;
        case 50: p[0] = R; break;
        case 51: p[0] = R; p[1] = A; break;
        case 23: {
            const uint32_t v = ((static_cast<uint32_t>(R) * 31u / 255u) << 11) |
                               ((static_cast<uint32_t>(G) * 63u / 255u) << 5) |
                               (static_cast<uint32_t>(B) * 31u / 255u);
            put16(p, static_cast<uint16_t>(v));
            break;
        }
        case 25: case 24: {
            const uint32_t al = (fmt == 25 && A >= 128) ? 1u : (fmt == 24 ? 1u : 0u);
            const uint32_t v = (al << 15) | ((static_cast<uint32_t>(R) * 31u / 255u) << 10) |
                               ((static_cast<uint32_t>(G) * 31u / 255u) << 5) |
                               (static_cast<uint32_t>(B) * 31u / 255u);
            put16(p, static_cast<uint16_t>(v));
            break;
        }
        case 31: {
            const uint32_t v = (static_cast<uint32_t>(R) * 1023u / 255u) |
                               ((static_cast<uint32_t>(G) * 1023u / 255u) << 10) |
                               ((static_cast<uint32_t>(B) * 1023u / 255u) << 20) |
                               ((static_cast<uint32_t>(A) * 3u / 255u) << 30);
            put32(p, v);
            break;
        }
        case 35: {
            const uint32_t v = (static_cast<uint32_t>(B) * 1023u / 255u) |
                               ((static_cast<uint32_t>(G) * 1023u / 255u) << 10) |
                               ((static_cast<uint32_t>(R) * 1023u / 255u) << 20) |
                               ((static_cast<uint32_t>(A) * 3u / 255u) << 30);
            put32(p, v);
            break;
        }
        case 60: {
            p[0] = static_cast<uint8_t>(static_cast<int32_t>((r * 2.0f - 1.0f) * 127.0f));
            p[1] = static_cast<uint8_t>(static_cast<int32_t>((g * 2.0f - 1.0f) * 127.0f));
            break;
        }
        case 63:
            p[0] = R; p[1] = G; p[2] = B; p[3] = A;
            break;
        case 64:
            put16(p + 0, static_cast<uint16_t>(static_cast<int16_t>((r * 2.0f - 1.0f) * 32767.0f)));
            put16(p + 2, static_cast<uint16_t>(static_cast<int16_t>((g * 2.0f - 1.0f) * 32767.0f)));
            break;
        case 62:
            p[0] = 0; p[1] = R; p[2] = G; p[3] = B;
            break;
        default:
            if (dbpp >= 4) { p[0] = B; p[1] = G; p[2] = R; p[3] = A; }
            else if (dbpp == 2) { p[0] = R; p[1] = A; }
            else if (dbpp == 1) { p[0] = R; }
            break;
    }
}

// Copy/scale one GPU image buffer (source VkFormat) into a CPU buffer in D3D format.
void convert_pixels(const uint8_t* src, VkFormat sfmt, uint32_t sw, uint32_t sh,
                    uint8_t* dst, uint32_t dw, uint32_t dh, uint32_t dpitch, uint32_t dfmt) {
    const uint32_t sbpp = vk_bpp(sfmt);
    const uint32_t dbpp = d3d9res::format_info(dfmt).bytes_per_block;
    if (sbpp == 0 || dbpp == 0 || sw == 0 || sh == 0 || dw == 0 || dh == 0) return;
    for (uint32_t y = 0; y < dh; ++y) {
        const uint32_t sy = (dh == sh) ? y : static_cast<uint32_t>(static_cast<uint64_t>(y) * sh / dh);
        const uint8_t* srow = src + static_cast<size_t>(sy < sh ? sy : sh - 1) * sw * sbpp;
        uint8_t* drow = dst + static_cast<size_t>(y) * dpitch;
        for (uint32_t x = 0; x < dw; ++x) {
            const uint32_t sx = (dw == sw) ? x : static_cast<uint32_t>(static_cast<uint64_t>(x) * sw / dw);
            float rgba[4];
            decode_vk_pixel(srow + static_cast<size_t>(sx < sw ? sx : sw - 1) * sbpp, sfmt, rgba);
            encode_d3d_pixel(drow + static_cast<size_t>(x) * dbpp, dfmt, rgba, dbpp);
        }
    }
}

struct FrameSlot {
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cb_up = VK_NULL_HANDLE, cb_main = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    bool submitted = false;
    VkBuffer ring = VK_NULL_HANDLE;
    VkDeviceMemory ring_mem = VK_NULL_HANDLE;
    uint8_t* ring_map = nullptr;
};

struct Renderer {
    AdrenoVulkanBackend* be = nullptr;
    VkDevice dev = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    bool disabled = false;
    bool ready = false;

    PFN_vkCmdBeginRenderingKHR cmd_begin_rendering = nullptr;
    PFN_vkCmdEndRenderingKHR cmd_end_rendering = nullptr;
    PFN_vkCmdPushDescriptorSetKHR cmd_push_desc = nullptr;

    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkPipelineLayout pl = VK_NULL_HANDLE;
    VkPipelineCache pcache = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties mem{};
    VkPhysicalDeviceLimits limits{};
    VkDeviceSize ubo_align = 256;

    FrameSlot slots[kFrames];
    uint64_t frame_no = 0;  // increments per present
    FrameSlot* fs = nullptr;
    bool frame_open = false;
    VkDeviceSize ring_off = 0;

    // dummy resources
    GpuImage dummy2d, dummycube, dummy3d;
    GpuBuffer zero_buf;
    VkSampler default_sampler = VK_NULL_HANDLE;

    std::unordered_map<uint64_t, GpuBuffer> buffers;
    std::unordered_map<uint64_t, GpuImage> images;  // by texture / surface key
    std::unordered_map<uint64_t, VkSampler> samplers;
    std::unordered_map<uint64_t, ShaderMod> shaders;  // key: hash ^ variant
    struct PipeEntry {
        VkPipeline pipe = VK_NULL_HANDLE;
        std::array<int8_t, 16> bind_map{};
        int8_t zero_binding = -1;
    };
    std::unordered_map<PKey, PipeEntry, PKeyHash> pipelines;
    // 1-entry fast path for get_pipeline (avoids unordered_map lookup on repeated state)
    bool last_pkey_valid = false;
    PKey last_pkey{};
    PipeEntry last_pipe_entry{};
    // Fast direct-mapped caches (avoid unordered_map & d3d9res::lookup in on_draw)
    struct BufFastEntry { uint64_t va = 0; GpuBuffer* g = nullptr; };
    struct ImgFastEntry { uint64_t va = 0; GpuImage* im = nullptr; };
    struct ShaderFastEntry { uint64_t va = 0; uint64_t hash = 0; uint32_t alpha_func = 0; bool vertex = false; ShaderMod* sm = nullptr; };
    BufFastEntry buf_fast[256]{};
    ImgFastEntry img_fast[256]{};
    ShaderFastEntry shader_cache[256]{};
    uint64_t last_rt_va = ~0ull, last_zs_va = ~0ull;
    uint32_t last_rt_fw = 0, last_rt_fh = 0;
    GpuImage* last_rt_img = nullptr;
    GpuImage* last_zs_img = nullptr;
    uint64_t last_rt_frame = ~0ull;
    std::vector<Retired> retired;
    GpuImage bb;  // fallback target for unknown render target pointers
    struct Snap { GpuImage im; uint32_t writes = 0; };
    std::unordered_map<GpuImage*, Snap> snaps;  // copies of targets that are sampled while bound
    GpuImage dummywhite;
    bool cur_srgb = false;
    bool bound_bias_valid = false;
    float bound_bias = 0.0f, bound_slope = 0.0f;

    // current pass
    GpuImage* cur_color = nullptr;
    GpuImage* cur_depth = nullptr;
    bool rendering = false;
    uint32_t rt_w = 0, rt_h = 0;
    GpuImage* last_color = nullptr;
    GpuImage* prev_present = nullptr;
    std::vector<GpuImage*> used_colors;  // distinct colour targets drawn this frame
    struct DumpItem { GpuBuffer buf; uint32_t w, h, fmt, d3dfmt; GpuImage* img; uint32_t draws; bool presented; };
    GpuImage* presented_img = nullptr;
    uint32_t frame_draw_idx = 0;
    uint32_t trace_lines = 0;
    uint32_t max_draw = 0;
    std::vector<DumpItem> dumps;
    // pick.txt: record which draws change the pixel in the middle of the screen
    static constexpr uint32_t kPickMax = 8192;
    struct PickItem { GpuImage* img; uint32_t fmt, draw; std::string info; };
    GpuBuffer pick_buf;
    std::vector<PickItem> picks;
    bool picking = false;
    int ui_log_left = 0;
    bool frame_drew = false;
    VkPipeline bound_pipeline = VK_NULL_HANDLE;
    bool bound_vp_valid = false;
    VkViewport bound_vp{};
    bool bound_sc_valid = false;
    VkRect2D bound_sc{};
    bool bound_pc_valid = false;
    float bound_pc[4] = {};
    bool bound_stencil_valid = false;
    uint32_t bound_sref = 0, bound_smask = 0, bound_swmask = 0;
    std::array<VkBuffer, kMaxBindings> bound_vb{};
    std::array<VkDeviceSize, kMaxBindings> bound_vb_off{};
    VkBuffer bound_ib = VK_NULL_HANDLE;
    VkDeviceSize bound_ib_off = 0;
    VkIndexType bound_it = VK_INDEX_TYPE_MAX_ENUM;
    // Descriptor push dedup state
    bool bound_desc_valid = false;
    VkDeviceSize bound_vs_o = ~0ull, bound_ps_o = ~0ull;
    uint32_t bound_desc_ni = 0;
    uint32_t bound_desc_bindings[20] = {};
    VkDescriptorImageInfo bound_desc_ii[20] = {};
    void reset_cmd_state() noexcept {
        bound_pipeline = VK_NULL_HANDLE;
        bound_vp_valid = false;
        bound_sc_valid = false;
        bound_pc_valid = false;
        bound_stencil_valid = false;
        bound_bias_valid = false;
        bound_vb.fill(VK_NULL_HANDLE);
        bound_vb_off.fill(0);
        bound_ib = VK_NULL_HANDLE;
        bound_ib_off = 0;
        bound_it = VK_INDEX_TYPE_MAX_ENUM;
        bound_desc_valid = false;
        bound_vs_o = bound_ps_o = ~0ull;
        bound_desc_ni = 0;
    }

    // constants cache
    uint64_t vs_gen = ~0ull, ps_gen = ~0ull;
    VkDeviceSize vs_off = 0, ps_off = 0;
    uint32_t vs_bytes = 0, ps_bytes = 0;
    uint64_t last_vs_hash = 0, last_ps_hash = 0;
    // per-frame cache of ring uploads of dynamic buffers is not needed (persistent buffers)

    // ---- memory ------------------------------------------------------------------------
    uint32_t find_mem(uint32_t bits, VkMemoryPropertyFlags want, VkMemoryPropertyFlags need) const {
        uint32_t fallback = UINT32_MAX;
        for (uint32_t i = 0; i < mem.memoryTypeCount; ++i) {
            if (!(bits & (1u << i))) continue;
            const VkMemoryPropertyFlags f = mem.memoryTypes[i].propertyFlags;
            if ((f & need) != need) continue;
            if ((f & want) == want) return i;
            if (fallback == UINT32_MAX) fallback = i;
        }
        return fallback;
    }

    bool make_buffer(VkDeviceSize size, VkBufferUsageFlags usage, GpuBuffer& out, bool want_map) {
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bi.size = size;
        bi.usage = usage;
        bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (vkCreateBuffer(dev, &bi, nullptr, &out.buf) != VK_SUCCESS) return false;
        VkMemoryRequirements mr;
        vkGetBufferMemoryRequirements(dev, out.buf, &mr);
        const uint32_t type = find_mem(mr.memoryTypeBits,
                                       VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                           VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                       VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (type == UINT32_MAX) return false;
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = mr.size;
        ai.memoryTypeIndex = type;
        if (vkAllocateMemory(dev, &ai, nullptr, &out.mem) != VK_SUCCESS) return false;
        if (vkBindBufferMemory(dev, out.buf, out.mem, 0) != VK_SUCCESS) return false;
        out.size = size;
        if (want_map && vkMapMemory(dev, out.mem, 0, VK_WHOLE_SIZE, 0, &out.map) != VK_SUCCESS) return false;
        return true;
    }

    void retire_buffer(GpuBuffer& b) {
        if (b.buf != VK_NULL_HANDLE || b.mem != VK_NULL_HANDLE) {
            retired.push_back({frame_no, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, b.buf, b.mem});
        }
        b = GpuBuffer{};
        for (auto& e : buf_fast) if (e.g == &b) e.va = 0, e.g = nullptr;
    }
    void retire_image(GpuImage& im) {
        auto snap = snaps.find(&im);
        if (snap != snaps.end()) {
            GpuImage& s = snap->second.im;
            retired.push_back({frame_no, s.img, s.view, VK_NULL_HANDLE, VK_NULL_HANDLE, s.mem});
            snaps.erase(snap);
        }
        if (im.img != VK_NULL_HANDLE || im.mem != VK_NULL_HANDLE) {
            retired.push_back({frame_no, im.img, im.view, im.att_view, VK_NULL_HANDLE, im.mem, im.view_srgb,
                               im.att_view_srgb});
        }
        im = GpuImage{};
        for (auto& e : img_fast) if (e.im == &im) e.va = 0, e.im = nullptr;
        if (last_rt_img == &im) { last_rt_va = ~0ull; last_rt_img = nullptr; }
        if (last_zs_img == &im) { last_zs_va = ~0ull; last_zs_img = nullptr; }
    }
    void collect_retired() {
        size_t w = 0;
        for (size_t i = 0; i < retired.size(); ++i) {
            Retired& r = retired[i];
            if (frame_no >= r.frame + kFrames + 1) {
                if (r.v0) vkDestroyImageView(dev, r.v0, nullptr);
                if (r.v1) vkDestroyImageView(dev, r.v1, nullptr);
                if (r.v2) vkDestroyImageView(dev, r.v2, nullptr);
                if (r.v3 != VK_NULL_HANDLE) vkDestroyImageView(dev, r.v3, nullptr);
                if (r.img) vkDestroyImage(dev, r.img, nullptr);
                if (r.buf) vkDestroyBuffer(dev, r.buf, nullptr);
                if (r.mem) vkFreeMemory(dev, r.mem, nullptr);
            } else {
                retired[w++] = r;
            }
        }
        retired.resize(w);
    }

    // ---- formats ---------------------------------------------------------------------------
    bool format_ok(VkFormat f, VkFormatFeatureFlags need) const {
        VkFormatProperties p;
        vkGetPhysicalDeviceFormatProperties(phys, f, &p);
        return (p.optimalTilingFeatures & need) == need;
    }

    FormatMap map_format(uint32_t f) const {
        FormatMap m;
        const VkComponentSwizzle R = VK_COMPONENT_SWIZZLE_R, G = VK_COMPONENT_SWIZZLE_G,
                                 ONE = VK_COMPONENT_SWIZZLE_ONE, ZERO = VK_COMPONENT_SWIZZLE_ZERO;
        switch (f) {
            case 21: m.fmt = VK_FORMAT_B8G8R8A8_UNORM; break;
            case 22: m.fmt = VK_FORMAT_B8G8R8A8_UNORM; m.swz.a = ONE; break;
            case 32: m.fmt = VK_FORMAT_R8G8B8A8_UNORM; break;
            case 33: m.fmt = VK_FORMAT_R8G8B8A8_UNORM; m.swz.a = ONE; break;  // X8B8G8R8
            case 23: m.fmt = VK_FORMAT_R5G6B5_UNORM_PACK16; break;
            case 25: m.fmt = VK_FORMAT_A1R5G5B5_UNORM_PACK16; break;
            case 24: m.fmt = VK_FORMAT_A1R5G5B5_UNORM_PACK16; m.swz.a = ONE; break;
            case 26: m.fmt = VK_FORMAT_B4G4R4A4_UNORM_PACK16;
                     // A4R4G4B4 packs A|R|G|B high->low; B4G4R4A4 packs B|G|R|A.
                     // Vulkan (R,G,B,A) yields D3D (G,R,A,B), so remap back to (R,G,B,A):
                     m.swz = {G, R, VK_COMPONENT_SWIZZLE_A, VK_COMPONENT_SWIZZLE_B};
                     break;
            case 28: m.fmt = VK_FORMAT_R8_UNORM; m.swz = {ZERO, ZERO, ZERO, R}; break;
            case 50: m.fmt = VK_FORMAT_R8_UNORM; m.swz = {R, R, R, ONE}; break;
            case 51: m.fmt = VK_FORMAT_R8G8_UNORM; m.swz = {R, R, R, G}; break;
            case 34: m.fmt = VK_FORMAT_R16G16_UNORM; break;
            case 36: m.fmt = VK_FORMAT_R16G16B16A16_UNORM; break;
            case 35: m.fmt = VK_FORMAT_A2R10G10B10_UNORM_PACK32; break;
            case 31: m.fmt = VK_FORMAT_A2B10G10R10_UNORM_PACK32; break;
            case 60: m.fmt = VK_FORMAT_R8G8_SNORM; break;
            case 62: m.fmt = VK_FORMAT_R8G8B8A8_UNORM; break;       // X8L8V8U8
            case 63: m.fmt = VK_FORMAT_R8G8B8A8_SNORM; break;
            case 64: m.fmt = VK_FORMAT_R16G16_SNORM; break;         // V16U16
            case 67: m.fmt = VK_FORMAT_A2B10G10R10_UNORM_PACK32; break;  // A2W10V10U10
            case 81: m.fmt = VK_FORMAT_R16_UNORM; break;            // L16
            case 111: m.fmt = VK_FORMAT_R16_SFLOAT; break;
            case 110: m.fmt = VK_FORMAT_R16G16B16A16_SNORM; break;   // Q16W16V16U16
            case 112: m.fmt = VK_FORMAT_R16G16_SFLOAT; break;
            case 113: m.fmt = VK_FORMAT_R16G16B16A16_SFLOAT; break;
            case 114: m.fmt = VK_FORMAT_R32_SFLOAT; break;
            case 115: m.fmt = VK_FORMAT_R32G32_SFLOAT; break;
            case 116: m.fmt = VK_FORMAT_R32G32B32A32_SFLOAT; break;
            case kFourccDxt1: m.fmt = VK_FORMAT_BC1_RGBA_UNORM_BLOCK; break;
            case kFourccDxt3: m.fmt = VK_FORMAT_BC2_UNORM_BLOCK; break;
            case kFourccDxt5: m.fmt = VK_FORMAT_BC3_UNORM_BLOCK; break;
            case kFourccAti1: m.fmt = VK_FORMAT_BC4_UNORM_BLOCK; break;
            case kFourccAti2: m.fmt = VK_FORMAT_BC5_UNORM_BLOCK; break;
            // depth / stencil
            case 80: case 70: case kFourccDf16:
                m.fmt = VK_FORMAT_D16_UNORM; m.depth = true; break;
            case 71: case 82:
                m.fmt = VK_FORMAT_D32_SFLOAT; m.depth = true; break;
            case 75: case 77: case 79: case 83: case kFourccIntz: case kFourccDf24: case kFourccRawz:
                m.depth = true;
                m.stencil = true;
                m.fmt = format_ok(VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)
                            ? VK_FORMAT_D24_UNORM_S8_UINT
                            : VK_FORMAT_D32_SFLOAT_S8_UINT;
                break;
            default: break;
        }
        return m;
    }

    // ---- images ----------------------------------------------------------------------------
    bool make_image(GpuImage& im, const d3d9res::ResourceView& v, uint32_t kind, bool as_rt_or_depth) {
        FormatMap fm = map_format(v.format);
        if (fm.fmt == VK_FORMAT_UNDEFINED) return false;
        // Decode BC1/BC2/BC3 textures to RGBA8 during upload. This avoids driver
        // support gaps for block-compressed sampling/transfer on Android GPUs.
        bool decode_bc = false;
        if (fm.fmt == VK_FORMAT_BC1_RGBA_UNORM_BLOCK || fm.fmt == VK_FORMAT_BC2_UNORM_BLOCK ||
            fm.fmt == VK_FORMAT_BC3_UNORM_BLOCK ||
            ((fm.fmt == VK_FORMAT_BC4_UNORM_BLOCK || fm.fmt == VK_FORMAT_BC5_UNORM_BLOCK) &&
             !format_ok(fm.fmt, VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT))) {
            decode_bc = true;
            fm.fmt = VK_FORMAT_R8G8B8A8_UNORM;
            fm.swz = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                      VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};
        }
        VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                  VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
        const bool wants_att = as_rt_or_depth || (v.usage & 0x1) || (v.usage & 0x2);
        if (fm.depth) {
            if (wants_att) usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
            if (wants_att) need |= VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT;
        } else if (wants_att) {
            usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
            need |= VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT;
        }
        if (!format_ok(fm.fmt, need)) {
            if (!fm.depth) return false;
            need &= ~static_cast<VkFormatFeatureFlags>(VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT);
            if (!format_ok(fm.fmt, need)) return false;
            usage &= ~static_cast<VkImageUsageFlags>(VK_IMAGE_USAGE_SAMPLED_BIT);
        }
        const bool cube = (kind == static_cast<uint32_t>(d3d9res::Kind::CubeTexture));
        const bool vol = (kind == static_cast<uint32_t>(d3d9res::Kind::VolumeTexture));
        uint32_t levels = v.levels ? v.levels : 1;
        uint32_t maxdim = std::max(v.width, std::max(v.height, vol ? v.depth : 1u));
        uint32_t full = 1;
        while ((maxdim >> full) > 0) ++full;
        levels = std::min(levels, full);

        VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        const bool srgb_capable = !fm.depth && !cube && !vol &&
                                  (fm.fmt == VK_FORMAT_R8G8B8A8_UNORM || fm.fmt == VK_FORMAT_B8G8R8A8_UNORM);
        ci.flags = (cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0) |
                   (srgb_capable ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0);
        ci.imageType = vol ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
        ci.format = fm.fmt;
        ci.extent = {std::max(v.width, 1u), std::max(v.height, 1u), vol ? std::max(v.depth, 1u) : 1u};
        ci.mipLevels = levels;
        ci.arrayLayers = cube ? 6 : 1;
        ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        ci.usage = usage;
        ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (vkCreateImage(dev, &ci, nullptr, &im.img) != VK_SUCCESS) return false;
        VkMemoryRequirements mr;
        vkGetImageMemoryRequirements(dev, im.img, &mr);
        const uint32_t type = find_mem(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
        if (type == UINT32_MAX) return false;
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = mr.size;
        ai.memoryTypeIndex = type;
        if (vkAllocateMemory(dev, &ai, nullptr, &im.mem) != VK_SUCCESS) return false;
        if (vkBindImageMemory(dev, im.img, im.mem, 0) != VK_SUCCESS) return false;

        im.fmt = fm.fmt;
        im.w = ci.extent.width;
        im.h = ci.extent.height;
        im.d = ci.extent.depth;
        im.levels = levels;
        im.layers = ci.arrayLayers;
        im.kind = kind;
        im.d3d_format = v.format;
        im.depth = fm.depth;
        im.stencil = fm.stencil;
        im.can_rt = wants_att;
        im.decode_bc = decode_bc;
        im.aspect = fm.depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
        const VkImageAspectFlags full_aspect =
            im.aspect | (fm.stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);

        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = im.img;
        vi.viewType = cube ? VK_IMAGE_VIEW_TYPE_CUBE : (vol ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D);
        vi.format = fm.fmt;
        vi.components = fm.swz;
        vi.subresourceRange = {im.aspect, 0, levels, 0, ci.arrayLayers};
        if (vkCreateImageView(dev, &vi, nullptr, &im.view) != VK_SUCCESS) return false;
        if (srgb_capable) {
            VkImageViewCreateInfo si = vi;
            si.format = (fm.fmt == VK_FORMAT_R8G8B8A8_UNORM) ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_B8G8R8A8_SRGB;
            if (vkCreateImageView(dev, &si, nullptr, &im.view_srgb) != VK_SUCCESS) im.view_srgb = VK_NULL_HANDLE;
        }
        if (wants_att && !cube && !vol) {
            VkImageViewCreateInfo ai2 = vi;
            ai2.viewType = VK_IMAGE_VIEW_TYPE_2D;
            ai2.components = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                              VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};
            ai2.subresourceRange = {full_aspect, 0, 1, 0, 1};
            if (vkCreateImageView(dev, &ai2, nullptr, &im.att_view) != VK_SUCCESS) return false;
            if (srgb_capable) {
                ai2.format = srgb_of(fm.fmt);
                if (vkCreateImageView(dev, &ai2, nullptr, &im.att_view_srgb) != VK_SUCCESS)
                    im.att_view_srgb = VK_NULL_HANDLE;
            }
        }
        return true;
    }

    VkImageAspectFlags full_aspect(const GpuImage& im) const {
        return im.aspect | (im.stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
    }

    void barrier(VkCommandBuffer cb, GpuImage& im, VkImageLayout to) {
        if (im.layout == to) return;
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.oldLayout = im.layout;
        b.newLayout = to;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = im.img;
        b.subresourceRange = {full_aspect(im), 0, im.levels, 0, im.layers};
        b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0,
                             nullptr, 0, nullptr, 1, &b);
        im.layout = to;
    }

    // ---- readback --------------------------------------------------------------------------------
    // End the active pass and submit/wait the open frame command buffers so all
    // recorded work is visible to the readback copy. The frame stays open with fresh
    // (empty) command buffers for the rest of the frame.
    bool flush_frame_for_readback() {
        if (rendering) end_rendering();
        if (!frame_open) return true;
        vkEndCommandBuffer(fs->cb_up);
        vkEndCommandBuffer(fs->cb_main);
        VkFence f = VK_NULL_HANDLE;
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (vkCreateFence(dev, &fi, nullptr, &f) != VK_SUCCESS) return false;
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        const VkCommandBuffer cbs[2] = {fs->cb_up, fs->cb_main};
        si.commandBufferCount = 2;
        si.pCommandBuffers = cbs;
        bool ok = vkQueueSubmit(queue, 1, &si, f) == VK_SUCCESS;
        if (ok) ok = vkWaitForFences(dev, 1, &f, VK_TRUE, 5000000000ull) == VK_SUCCESS;
        vkDestroyFence(dev, f, nullptr);
        if (!ok) return false;
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkResetCommandBuffer(fs->cb_up, 0);
        vkResetCommandBuffer(fs->cb_main, 0);
        vkBeginCommandBuffer(fs->cb_up, &bi);
        vkBeginCommandBuffer(fs->cb_main, &bi);
        rendering = false;
        cur_color = cur_depth = nullptr;
        reset_cmd_state();  // new command buffers: nothing is bound any more
        return true;
    }

    bool readback(uint64_t va, void* dst, uint32_t dw, uint32_t dh, uint32_t pitch, uint32_t dfmt) {
        if (!ready || disabled || dst == nullptr || dw == 0 || dh == 0 || pitch == 0) return false;
        ++g_n_readback;
        NsAcc rb(g_ns_readback);
        d3d9res::ResourceView v;
        if (!d3d9res::lookup(va, &v)) return false;
        uint64_t key = va;
        if (v.container != 0) {
            d3d9res::ResourceView cv;
            if (d3d9res::lookup(v.container, &cv)) key = v.container;
        }
        auto it = images.find(key);
        if (it == images.end()) return false;
        GpuImage& im = it->second;
        if (im.img == VK_NULL_HANDLE || im.depth) return false;
        if (frame_open && im.pc_color) flush_clear(&im);
        if (!flush_frame_for_readback()) return false;
        const uint32_t sbpp = vk_bpp(im.fmt);
        if (sbpp == 0) return false;
        const VkDeviceSize size = static_cast<VkDeviceSize>(im.w) * im.h * sbpp;
        if (size == 0 || size > (512ull << 20)) return false;
        GpuBuffer st;
        if (!make_buffer(size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, st, true)) {
            retire_buffer(st);
            return false;
        }
        VkCommandPool pool = slots[0].pool;
        VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cai.commandPool = pool;
        cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cai.commandBufferCount = 1;
        VkCommandBuffer cb = VK_NULL_HANDLE;
        if (vkAllocateCommandBuffers(dev, &cai, &cb) != VK_SUCCESS) {
            retire_buffer(st);
            return false;
        }
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(cb, &bi);
        const VkImageLayout restore = im.can_rt ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
                                                : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        barrier(cb, im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy c{};
        c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        c.imageExtent = {im.w, im.h, 1};
        vkCmdCopyImageToBuffer(cb, im.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, st.buf, 1, &c);
        barrier(cb, im, restore);
        vkEndCommandBuffer(cb);
        VkFence f = VK_NULL_HANDLE;
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        bool ok = vkCreateFence(dev, &fi, nullptr, &f) == VK_SUCCESS;
        if (ok) {
            VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            si.commandBufferCount = 1;
            si.pCommandBuffers = &cb;
            ok = vkQueueSubmit(queue, 1, &si, f) == VK_SUCCESS;
            if (ok) ok = vkWaitForFences(dev, 1, &f, VK_TRUE, 5000000000ull) == VK_SUCCESS;
        }
        if (f != VK_NULL_HANDLE) vkDestroyFence(dev, f, nullptr);
        vkFreeCommandBuffers(dev, pool, 1, &cb);
        if (ok) convert_pixels(static_cast<const uint8_t*>(st.map), im.fmt, im.w, im.h,
                               static_cast<uint8_t*>(dst), dw, dh, pitch, dfmt);
        vkDestroyBuffer(dev, st.buf, nullptr);
        vkFreeMemory(dev, st.mem, nullptr);
        return ok;
    }

    // ---- init ------------------------------------------------------------------------------------
    bool init() {
        be = &AdrenoVulkanBackend::instance();
        if (!be->is_initialized() || !be->has_swapchain()) return false;  // retry later
        if (!be->renderer_features_ok()) {
            logf("disabled: dynamic rendering / push descriptors missing");
            disabled = true;
            return false;
        }
        dev = be->device();
        phys = be->physical_device();
        queue = be->graphics_queue();
        mem = be->memory_properties();
        limits = be->limits();
        ubo_align = std::max<VkDeviceSize>(limits.minUniformBufferOffsetAlignment, 256);

        cmd_begin_rendering = reinterpret_cast<PFN_vkCmdBeginRenderingKHR>(be->device_proc("vkCmdBeginRenderingKHR"));
        cmd_end_rendering = reinterpret_cast<PFN_vkCmdEndRenderingKHR>(be->device_proc("vkCmdEndRenderingKHR"));
        if (!cmd_begin_rendering) cmd_begin_rendering = reinterpret_cast<PFN_vkCmdBeginRenderingKHR>(be->device_proc("vkCmdBeginRendering"));
        if (!cmd_end_rendering) cmd_end_rendering = reinterpret_cast<PFN_vkCmdEndRenderingKHR>(be->device_proc("vkCmdEndRendering"));
        cmd_push_desc = reinterpret_cast<PFN_vkCmdPushDescriptorSetKHR>(be->device_proc("vkCmdPushDescriptorSetKHR"));
        if (!cmd_begin_rendering || !cmd_end_rendering || !cmd_push_desc) {
            logf("disabled: entry points missing");
            disabled = true;
            return false;
        }

        // descriptor set layout (push)
        std::array<VkDescriptorSetLayoutBinding, 2 + 16 + 4> bind{};
        uint32_t n = 0;
        bind[n++] = {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr};
        bind[n++] = {1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        for (uint32_t i = 0; i < 16; ++i)
            bind[n++] = {2 + i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        for (uint32_t i = 0; i < 4; ++i)
            bind[n++] = {18 + i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo dli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        dli.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
        dli.bindingCount = n;
        dli.pBindings = bind.data();
        if (vkCreateDescriptorSetLayout(dev, &dli, nullptr, &dsl) != VK_SUCCESS) return fail("dsl");
        VkPushConstantRange pcr{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16};
        VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pli.setLayoutCount = 1;
        pli.pSetLayouts = &dsl;
        pli.pushConstantRangeCount = 1;
        pli.pPushConstantRanges = &pcr;
        if (vkCreatePipelineLayout(dev, &pli, nullptr, &pl) != VK_SUCCESS) return fail("pl");
        VkPipelineCacheCreateInfo pci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
        if (vkCreatePipelineCache(dev, &pci, nullptr, &pcache) != VK_SUCCESS) return fail("pcache");

        for (FrameSlot& s : slots) {
            VkCommandPoolCreateInfo cpi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
            cpi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
            cpi.queueFamilyIndex = be->graphics_queue_family();
            if (vkCreateCommandPool(dev, &cpi, nullptr, &s.pool) != VK_SUCCESS) return fail("pool");
            VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            cai.commandPool = s.pool;
            cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            cai.commandBufferCount = 1;
            if (vkAllocateCommandBuffers(dev, &cai, &s.cb_up) != VK_SUCCESS) return fail("cb");
            if (vkAllocateCommandBuffers(dev, &cai, &s.cb_main) != VK_SUCCESS) return fail("cb");
            VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            if (vkCreateFence(dev, &fi, nullptr, &s.fence) != VK_SUCCESS) return fail("fence");
            GpuBuffer rb;
            if (!make_buffer(kRingSize,
                             VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                                 VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                             rb, true))
                return fail("ring");
            s.ring = rb.buf;
            s.ring_mem = rb.mem;
            s.ring_map = static_cast<uint8_t*>(rb.map);
        }

        if (!make_buffer(256, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, zero_buf, true)) return fail("zero");
        std::memset(zero_buf.map, 0, 256);
        std::memset(static_cast<uint8_t*>(zero_buf.map) + 128, 0x80, 16);  // grey, for flatlight.txt
        {   // neutral UBYTE4 tangent/normal (128,128,255,255) at offset 160, for nrmflat.txt
            uint8_t* n = static_cast<uint8_t*>(zero_buf.map) + 160;
            for (int i = 0; i < 4; ++i) { n[i * 4 + 0] = 128; n[i * 4 + 1] = 128; n[i * 4 + 2] = 255; n[i * 4 + 3] = 255; }
        }
        default_sampler = get_sampler(d3d9rec::SamplerRecord{3, 3, 3, 2, 2, 2, 1});
        if (!make_dummies()) return fail("dummies");
        {   // which D3D9 vertex element types the GPU can really fetch (USCALED/SSCALED are optional in Vulkan)
            std::string bad;
            for (uint32_t t = 0; t <= 16; ++t) {
                VkFormatProperties p{};
                vkGetPhysicalDeviceFormatProperties(phys, decl_format(t), &p);
                if ((p.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) == 0) bad += " type" + std::to_string(t);
            }
            logf("vertex formats NOT supported for fetch:%s", bad.empty() ? " none" : bad.c_str());
        }
        ready = true;
        logf("diag switches: uvfix=%d flatlm=%d diag=%d noshadow=%d whitetex=%d flatlight=%d flatdiff=%d mip0=%d zless=%d nrmflat=%d flatcube=%d nobias=%d skipps=%08x",
             uv_fix_enabled() ? 1 : 0, flat_lightmap() ? 1 : 0, diag_enabled() ? 1 : 0, shadows_disabled() ? 1 : 0, white_textures() ? 1 : 0,
             flat_light() ? 1 : 0, flat_diffuse() ? 1 : 0, force_mip0() ? 1 : 0,
             z_less_equal() ? 1 : 0, flat_normals() ? 1 : 0, flat_cube() ? 1 : 0,
             no_depth_bias() ? 1 : 0, skip_ps_hash());
        logf("renderer ready (ring=%lluMB, uboAlign=%llu)", (unsigned long long)(kRingSize >> 20),
             (unsigned long long)ubo_align);
        return true;
    }

    bool fail(const char* what) {
        logf("init failed at %s; renderer disabled", what);
        disabled = true;
        return false;
    }

    bool make_dummies() {
        auto mk = [&](GpuImage& im, uint32_t kind, uint32_t depth) {
            d3d9res::ResourceView v;
            v.kind = static_cast<d3d9res::Kind>(kind);
            v.format = 21;
            v.width = v.height = 1;
            v.depth = depth;
            v.levels = 1;
            return make_image(im, v, kind, false);
        };
        if (!mk(dummy2d, static_cast<uint32_t>(d3d9res::Kind::Texture), 1)) return false;
        if (!mk(dummycube, static_cast<uint32_t>(d3d9res::Kind::CubeTexture), 1)) return false;
        if (!mk(dummy3d, static_cast<uint32_t>(d3d9res::Kind::VolumeTexture), 1)) return false;
        if (!mk(dummywhite, static_cast<uint32_t>(d3d9res::Kind::Texture), 1)) return false;
        // Clear them to opaque black with a one-shot submission.
        VkCommandPool pool = slots[0].pool;
        VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cai.commandPool = pool;
        cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cai.commandBufferCount = 1;
        VkCommandBuffer cb;
        if (vkAllocateCommandBuffers(dev, &cai, &cb) != VK_SUCCESS) return false;
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(cb, &bi);
        VkClearColorValue black{};
        black.float32[3] = 1.0f;
        for (GpuImage* im : {&dummy2d, &dummycube, &dummy3d, &dummywhite}) {
            if (im == &dummywhite) black.float32[0] = black.float32[1] = black.float32[2] = 1.0f;
            barrier(cb, *im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkImageSubresourceRange r{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, im->layers};
            vkCmdClearColorImage(cb, im->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &r);
            barrier(cb, *im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
        vkEndCommandBuffer(cb);
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cb;
        if (vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE) != VK_SUCCESS) return false;
        vkQueueWaitIdle(queue);
        vkFreeCommandBuffers(dev, pool, 1, &cb);
        return true;
    }

    // ---- samplers ----------------------------------------------------------------------------------
    static VkSamplerAddressMode addr_mode(uint32_t a) {
        switch (a) {
            case 1: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
            case 2: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
            case 4: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
            case 5: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
            default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        }
    }
    struct SamplerFastEntry {
        d3d9rec::SamplerRecord rec{};
        VkSampler smp = VK_NULL_HANDLE;
    };
    SamplerFastEntry sampler_fast[64]{};

    VkSampler get_sampler(const d3d9rec::SamplerRecord& s) {
        const uint64_t h = (static_cast<uint64_t>(s.address_u) * 0x9E3779B1u) ^
                           (static_cast<uint64_t>(s.address_v) * 0x85EBCA6Bu) ^
                           (static_cast<uint64_t>(s.address_w) * 0xC2B2AE35u) ^
                           (static_cast<uint64_t>(s.mag_filter) << 8) ^
                           (static_cast<uint64_t>(s.min_filter) << 12) ^
                           (static_cast<uint64_t>(s.mip_filter) << 16) ^
                           (static_cast<uint64_t>(s.max_anisotropy) << 20) ^
                           (static_cast<uint64_t>(s.srgb) << 28);
        SamplerFastEntry& fe = sampler_fast[(h ^ (h >> 16)) & 63];
        if (__builtin_expect(fe.smp != VK_NULL_HANDLE && std::memcmp(&fe.rec, &s, sizeof(s)) == 0, 1)) {
            return fe.smp;
        }
        const uint64_t key = fnv(&s, sizeof(s));
        auto it = samplers.find(key);
        if (it != samplers.end()) {
            fe = {s, it->second};
            return it->second;
        }
        VkSamplerCreateInfo ci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        const bool aniso = (s.min_filter == 3 || s.mag_filter == 3) && s.max_anisotropy > 1 &&
                           limits.maxSamplerAnisotropy > 1.0f;
        ci.magFilter = (s.mag_filter == 1) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
        ci.minFilter = (s.min_filter == 1) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
        ci.mipmapMode = (s.mip_filter == 2 || s.mip_filter == 3) ? VK_SAMPLER_MIPMAP_MODE_LINEAR
                                                                  : VK_SAMPLER_MIPMAP_MODE_NEAREST;
        ci.addressModeU = addr_mode(s.address_u);
        ci.addressModeV = addr_mode(s.address_v);
        ci.addressModeW = addr_mode(s.address_w);
        ci.anisotropyEnable = aniso ? VK_TRUE : VK_FALSE;
        ci.maxAnisotropy = aniso ? std::min<float>(static_cast<float>(s.max_anisotropy), limits.maxSamplerAnisotropy) : 1.0f;
        ci.minLod = 0.0f;
        ci.maxLod = (s.mip_filter == 0 || force_mip0()) ? 0.0f : VK_LOD_CLAMP_NONE;
        ci.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
        VkSampler smp = VK_NULL_HANDLE;
        if (vkCreateSampler(dev, &ci, nullptr, &smp) != VK_SUCCESS) smp = default_sampler;
        samplers[key] = smp;
        fe = {s, smp};
        return smp;
    }

    // ---- frame ----------------------------------------------------------------------------------------
    bool begin_frame() {
        if (frame_open) return true;
        fs = &slots[frame_no % kFrames];
        if (fs->submitted) {
            NsAcc gw(g_ns_gpuwait);
            vkWaitForFences(dev, 1, &fs->fence, VK_TRUE, UINT64_MAX);
            vkResetFences(dev, 1, &fs->fence);
            fs->submitted = false;
        }
        collect_retired();
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkResetCommandBuffer(fs->cb_up, 0);
        vkResetCommandBuffer(fs->cb_main, 0);
        if (vkBeginCommandBuffer(fs->cb_up, &bi) != VK_SUCCESS) return false;
        if (vkBeginCommandBuffer(fs->cb_main, &bi) != VK_SUCCESS) return false;
        ring_off = 0;
        vs_gen = ps_gen = ~0ull;
        last_rt_va = last_zs_va = ~0ull;
        last_rt_img = last_zs_img = nullptr;
        last_rt_frame = frame_no;
        reset_cmd_state();
        rendering = false;
        cur_color = cur_depth = nullptr;
        last_color = nullptr;
        presented_img = nullptr;
        frame_draw_idx = 0;
        if (frame_no % 30 == 0) {  // debug: /sdcard/Outlast/maxdraw.txt limits draws per frame (0 = all)
            max_draw = 0;
            if (FILE* mf = std::fopen("/sdcard/Outlast/maxdraw.txt", "r")) {
                unsigned v = 0;
                if (std::fscanf(mf, "%u", &v) == 1) max_draw = v;
                std::fclose(mf);
            }
        }
        ui_log_left = (frame_no % 150 == 0 && access("/sdcard/Outlast/ui.txt", F_OK) == 0) ? 250 : 0;
        picking = false;
        picks.clear();
        if (frame_no % 150 == 0 && access("/sdcard/Outlast/pick.txt", F_OK) == 0) {
            if (pick_buf.buf == VK_NULL_HANDLE &&
                !make_buffer(kPickMax * 16ull, VK_BUFFER_USAGE_TRANSFER_DST_BIT, pick_buf, true))
                retire_buffer(pick_buf);
            picking = pick_buf.buf != VK_NULL_HANDLE;
        }
        frame_drew = false;
        used_colors.clear();
        frame_open = true;
        return true;
    }

    VkDeviceSize ring_alloc(VkDeviceSize size, VkDeviceSize align) {
        const VkDeviceSize off = (ring_off + align - 1) & ~(align - 1);
        if (off + size > kRingSize) return ~0ull;
        ring_off = off + size;
        return off;
    }

    // ---- buffers ---------------------------------------------------------------------------------------
    // Returns the VkBuffer and base offset holding the resource's current contents, or null.
    // Dynamic buffers updated while still in flight sub-allocate from the persistent frame ring
    // instead of retiring and reallocating a whole VkBuffer.
    VkBuffer get_buffer(uint64_t va, VkBufferUsageFlags usage, VkDeviceSize& out_off) {
        out_off = 0;
        d3d9res::ResourceView v;
        if (!d3d9res::lookup(va, &v) || v.data == nullptr || v.size_bytes == 0) return VK_NULL_HANDLE;
        BufFastEntry& bfe = buf_fast[((va >> 4) ^ (va >> 12)) & 255];
        GpuBuffer* gp = (bfe.va == va) ? bfe.g : nullptr;
        if (gp == nullptr) {
            gp = &buffers[va];
            bfe.va = va;
            bfe.g = gp;
        }
        GpuBuffer& g = *gp;
        const uint32_t gen = v.dirty_generation;
        if (g.buf != VK_NULL_HANDLE && g.size == v.size_bytes && g.gen == gen) {
            g.last_frame = frame_no;
            return g.buf;
        }
        if (g.buf != VK_NULL_HANDLE && g.size == v.size_bytes && g.last_frame + 2 < frame_no) {
            std::memcpy(g.map, v.data, v.size_bytes);  // GPU is done with it: update in place
            g.gen = gen;
            g.last_frame = frame_no;
            g.dyn_frame = ~0ull;
            ++g_stats.buf_uploads;
            return g.buf;
        }
        // In-flight dynamic update: reuse this frame's ring slice if gen matches, else sub-allocate.
        if (g.size == v.size_bytes && g.buf != VK_NULL_HANDLE) {
            if (g.dyn_frame == frame_no && g.dyn_gen == gen) {
                out_off = g.dyn_off;
                return fs->ring;
            }
            const VkDeviceSize ro = ring_alloc(v.size_bytes, 16);
            if (ro != ~0ull) {
                std::memcpy(fs->ring_map + ro, v.data, v.size_bytes);
                g.dyn_frame = frame_no;
                g.dyn_gen = gen;
                g.dyn_off = ro;
                out_off = ro;
                ++g_stats.buf_dyn_ring;
                return fs->ring;
            }
        }
        retire_buffer(g);
        if (!make_buffer(v.size_bytes, usage, g, true)) {
            retire_buffer(g);
            return VK_NULL_HANDLE;
        }
        std::memcpy(g.map, v.data, v.size_bytes);
        g.gen = gen;
        g.last_frame = frame_no;
        g.dyn_frame = ~0ull;
        ++g_stats.buf_uploads;
        return g.buf;
    }

    // ---- images from D3D resources ----------------------------------------------------------------------
    static uint32_t level_rows(const d3d9res::ResourceView& v, uint32_t level) {
        return std::max(1u, (std::max(1u, v.height >> level) + v.block_h - 1) / v.block_h);
    }
    static uint32_t level_row_blocks(const d3d9res::ResourceView& v, uint32_t level) {
        return std::max(1u, (std::max(1u, v.width >> level) + v.block_w - 1) / v.block_w);
    }

    void bc_palette(uint16_t c0, uint16_t c1, bool allow_3color, uint8_t pal[4][4]) {
        auto expand = [](uint16_t c, uint8_t out[3]) {
            const uint8_t r5 = (c >> 11) & 31, g6 = (c >> 5) & 63, b5 = c & 31;
            out[0] = static_cast<uint8_t>((r5 << 3) | (r5 >> 2));
            out[1] = static_cast<uint8_t>((g6 << 2) | (g6 >> 4));
            out[2] = static_cast<uint8_t>((b5 << 3) | (b5 >> 2));
        };
        uint8_t rgb[4][3];
        expand(c0, rgb[0]);
        expand(c1, rgb[1]);
        if (allow_3color && c0 <= c1) {
            for (int k = 0; k < 3; ++k) rgb[2][k] = static_cast<uint8_t>((rgb[0][k] + rgb[1][k]) / 2);
            rgb[3][0] = rgb[3][1] = rgb[3][2] = 0;
            for (int p = 0; p < 3; ++p) { pal[p][0] = rgb[p][0]; pal[p][1] = rgb[p][1]; pal[p][2] = rgb[p][2]; pal[p][3] = 255; }
            pal[3][0] = pal[3][1] = pal[3][2] = 0; pal[3][3] = 0;
        } else {
            for (int k = 0; k < 3; ++k) {
                rgb[2][k] = static_cast<uint8_t>((2 * rgb[0][k] + rgb[1][k]) / 3);
                rgb[3][k] = static_cast<uint8_t>((rgb[0][k] + 2 * rgb[1][k]) / 3);
            }
            for (int p = 0; p < 4; ++p) { pal[p][0] = rgb[p][0]; pal[p][1] = rgb[p][1]; pal[p][2] = rgb[p][2]; pal[p][3] = 255; }
        }
    }

    // Decode one 8-byte BC4 (DXT5 alpha) 4x4 block into 16 8-bit values.
    static void decode_bc4_block(const uint8_t* s, uint8_t out[16]) {
        const uint8_t a0 = s[0], a1 = s[1];
        uint8_t ap[8];
        ap[0] = a0; ap[1] = a1;
        if (a0 > a1) {
            for (int k = 1; k <= 6; ++k) ap[1 + k] = static_cast<uint8_t>(((7 - k) * a0 + k * a1) / 7);
        } else {
            for (int k = 1; k <= 4; ++k) ap[1 + k] = static_cast<uint8_t>(((5 - k) * a0 + k * a1) / 5);
            ap[6] = 0; ap[7] = 255;
        }
        uint64_t abits = 0;
        for (int i = 0; i < 6; ++i) abits |= static_cast<uint64_t>(s[2 + i]) << (8 * i);
        for (int p = 0; p < 16; ++p) out[p] = ap[(abits >> (3 * p)) & 7];
    }

    // Decode one 4x4 block of DXT1/3/5 or BC4/BC5 (ATI1/ATI2) to 16 RGBA pixels (row-major).
    void decode_bc_block(const uint8_t* s, uint32_t d3dfmt, uint8_t px[16][4]) {
        if (d3dfmt == kFourccAti1 || d3dfmt == kFourccAti2) {
            uint8_t r[16], g[16];
            decode_bc4_block(s, r);
            if (d3dfmt == kFourccAti2) decode_bc4_block(s + 8, g);
            else std::memset(g, 0, sizeof(g));
            for (int p = 0; p < 16; ++p) {
                px[p][0] = r[p]; px[p][1] = g[p]; px[p][2] = 0; px[p][3] = 255;
            }
            return;
        }
        const bool dxt1 = (d3dfmt == kFourccDxt1);
        const uint8_t* c = dxt1 ? s : (s + 8);
        const uint16_t c0 = static_cast<uint16_t>(c[0] | (c[1] << 8));
        const uint16_t c1 = static_cast<uint16_t>(c[2] | (c[3] << 8));
        uint8_t pal[4][4];
        bc_palette(c0, c1, dxt1, pal);
        const uint32_t bits = static_cast<uint32_t>(c[4]) | (static_cast<uint32_t>(c[5]) << 8) |
                              (static_cast<uint32_t>(c[6]) << 16) | (static_cast<uint32_t>(c[7]) << 24);
        uint8_t alpha[16];
        if (d3dfmt == kFourccDxt5) {
            decode_bc4_block(s, alpha);
        } else if (d3dfmt == kFourccDxt3) {
            for (int p = 0; p < 16; ++p) {
                const uint8_t nib = (s[p >> 1] >> ((p & 1) ? 4 : 0)) & 0xF;
                alpha[p] = static_cast<uint8_t>(nib * 17);
            }
        }
        for (int p = 0; p < 16; ++p) {
            const int idx = (bits >> (2 * p)) & 3;
            px[p][0] = pal[idx][0];
            px[p][1] = pal[idx][1];
            px[p][2] = pal[idx][2];
            px[p][3] = dxt1 ? pal[idx][3] : alpha[p];
        }
    }

    // Staging copy for a BC image decoded to tightly packed RGBA8.
    bool upload_bc_decoded(GpuImage& im, uint64_t va, const d3d9res::ResourceView& v, uint64_t total) {
        if (total == 0) return false;
        GpuBuffer st;
        VkBuffer st_buf = VK_NULL_HANDLE;
        uint8_t* st_map = nullptr;
        VkDeviceSize st_base = 0;
        bool use_ring = false;
        if (total <= (4ull << 20) && ring_off + total + (16ull << 20) <= kRingSize) {
            const VkDeviceSize ro = ring_alloc(total, 16);
            if (ro != ~0ull) {
                use_ring = true;
                st_buf = fs->ring;
                st_map = fs->ring_map + ro;
                st_base = ro;
            }
        }
        if (!use_ring) {
            if (!make_buffer(total, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, st, true)) {
                retire_buffer(st);
                return false;
            }
            st_buf = st.buf;
            st_map = static_cast<uint8_t*>(st.map);
            st_base = 0;
        }
        std::vector<VkBufferImageCopy> regions;
        uint64_t off = 0;
        const uint32_t faces = im.layers;
        for (uint32_t f = 0; f < faces; ++f) {
            for (uint32_t l = 0; l < im.levels; ++l) {
                const uint8_t* src = d3d9res::level_data(va, f, l);
                const uint32_t pitch = d3d9res::level_pitch(va, f, l);
                const uint32_t lw = std::max(1u, im.w >> l), lh = std::max(1u, im.h >> l);
                const uint32_t bw = (lw + 3) / 4, bh = (lh + 3) / 4;
                uint8_t* dst = st_map + off;
                if (src != nullptr && pitch >= bw * v.block_bytes) {
                    for (uint32_t by = 0; by < bh; ++by) {
                        for (uint32_t bx = 0; bx < bw; ++bx) {
                            uint8_t px[16][4];
                            decode_bc_block(src + static_cast<uint64_t>(by) * pitch + bx * v.block_bytes,
                                            im.d3d_format, px);
                            for (uint32_t py = 0; py < 4; ++py) {
                                const uint32_t y = by * 4 + py;
                                if (y >= lh) break;
                                for (uint32_t pxx = 0; pxx < 4; ++pxx) {
                                    const uint32_t x = bx * 4 + pxx;
                                    if (x >= lw) break;
                                    std::memcpy(dst + (static_cast<uint64_t>(y) * lw + x) * 4, px[py * 4 + pxx], 4);
                                }
                            }
                        }
                    }
                } else {
                    std::memset(dst, 0, static_cast<uint64_t>(lw) * lh * 4);
                }
                VkBufferImageCopy c{};
                c.bufferOffset = st_base + off;
                c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, f, 1};
                c.imageExtent = {lw, lh, 1};
                regions.push_back(c);
                off += (static_cast<uint64_t>(lw) * lh * 4 + 15) & ~15ull;
            }
        }
        VkCommandBuffer ucb = fs->cb_up;
        if (im.can_rt || im.layout != VK_IMAGE_LAYOUT_UNDEFINED) {
            // Preserve draw order for already-used dynamic textures and RT textures.
            end_rendering();
            ucb = fs->cb_main;
            im.pc_color = false;  // the CPU copy is newer than a pending clear
        }
        ++im.writes;
        barrier(ucb, im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vkCmdCopyBufferToImage(ucb, st_buf, im.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                               static_cast<uint32_t>(regions.size()), regions.data());
        barrier(ucb, im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        if (!use_ring) retire_buffer(st);
        ++g_stats.tex_uploads;
        g_stats.tex_bytes += total;
        return true;
    }

    void upload_texture(GpuImage& im, uint64_t va, const d3d9res::ResourceView& v) {
        if (im.decode_bc) {
            uint64_t total = 0;
            for (uint32_t f = 0; f < im.layers; ++f) {
                for (uint32_t l = 0; l < im.levels; ++l) {
                    total += (static_cast<uint64_t>(std::max(1u, im.w >> l)) * std::max(1u, im.h >> l) * 4 + 15) & ~15ull;
                }
            }
            if (total == 0 || total > (512ull << 20)) return;
            upload_bc_decoded(im, va, v, total);
            return;
        }
        // staging size
        uint64_t total = 0;
        const uint32_t faces = im.layers;
        const uint32_t depth0 = std::max(1u, im.d);
        for (uint32_t f = 0; f < faces; ++f)
            for (uint32_t l = 0; l < im.levels; ++l)
                total += (static_cast<uint64_t>(level_row_blocks(v, l)) * v.block_bytes * level_rows(v, l) *
                          std::max(1u, depth0 >> l) + 15) & ~15ull;
        if (total == 0 || total > (512ull << 20)) return;
        GpuBuffer st;
        VkBuffer st_buf = VK_NULL_HANDLE;
        uint8_t* st_map = nullptr;
        VkDeviceSize st_base = 0;
        bool use_ring = false;
        // Stage small/medium uploads in the persistent frame ring to avoid per-texture vkAllocateMemory.
        if (total <= (4ull << 20) && ring_off + total + (16ull << 20) <= kRingSize) {
            const VkDeviceSize ro = ring_alloc(total, 16);
            if (ro != ~0ull) {
                use_ring = true;
                st_buf = fs->ring;
                st_map = fs->ring_map + ro;
                st_base = ro;
            }
        }
        if (!use_ring) {
            if (!make_buffer(total, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, st, true)) {
                retire_buffer(st);
                return;
            }
            st_buf = st.buf;
            st_map = static_cast<uint8_t*>(st.map);
            st_base = 0;
        }
        std::vector<VkBufferImageCopy> regions;
        uint64_t off = 0;
        for (uint32_t f = 0; f < faces; ++f) {
            for (uint32_t l = 0; l < im.levels; ++l) {
                const uint8_t* src = d3d9res::level_data(va, f, l);
                const uint32_t pitch = d3d9res::level_pitch(va, f, l);
                const uint32_t row_bytes = level_row_blocks(v, l) * v.block_bytes;
                const uint32_t rows = level_rows(v, l) * std::max(1u, depth0 >> l);
                const uint64_t lvl_bytes = static_cast<uint64_t>(row_bytes) * rows;
                if (src != nullptr && pitch >= row_bytes) {
                    uint8_t* dst = st_map + off;
                    if (pitch == row_bytes) {
                        std::memcpy(dst, src, lvl_bytes);
                    } else {
                        for (uint32_t r = 0; r < rows; ++r)
                            std::memcpy(dst + static_cast<uint64_t>(r) * row_bytes, src + static_cast<uint64_t>(r) * pitch, row_bytes);
                    }
                } else {
                    std::memset(st_map + off, 0, lvl_bytes);
                }
                VkBufferImageCopy c{};
                c.bufferOffset = st_base + off;
                c.imageSubresource = {im.aspect, l, f, 1};
                c.imageExtent = {std::max(1u, im.w >> l), std::max(1u, im.h >> l), std::max(1u, depth0 >> l)};
                regions.push_back(c);
                off += (lvl_bytes + 15) & ~15ull;
            }
        }
        // layout: -> TRANSFER_DST -> SHADER_READ (in the upload command buffer)
        VkCommandBuffer ucb = fs->cb_up;
        if (im.can_rt || im.layout != VK_IMAGE_LAYOUT_UNDEFINED) {
            // Preserve draw order for already-used dynamic textures and RT textures.
            end_rendering();
            ucb = fs->cb_main;
            im.pc_color = false;  // the CPU copy is newer than a pending clear
        }
        ++im.writes;
        barrier(ucb, im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vkCmdCopyBufferToImage(ucb, st_buf, im.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                               static_cast<uint32_t>(regions.size()), regions.data());
        barrier(ucb, im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        if (!use_ring) retire_buffer(st);  // freed after the frames in flight finish
        ++g_stats.tex_uploads;
        g_stats.tex_bytes += total;
    }

    // Sampled image for a bound D3D texture; returns the dummy when not usable.
    GpuImage* get_texture(uint64_t va, uint32_t want_dim) {
        GpuImage* dummy = (want_dim == 3) ? &dummycube : (want_dim == 4 ? &dummy3d : &dummy2d);
        if (va == 0) return dummy;
        d3d9res::ResourceView v;
        if (!d3d9res::lookup(va, &v)) return dummy;
        const bool is2d = v.kind == d3d9res::Kind::Texture;
        const bool iscube = v.kind == d3d9res::Kind::CubeTexture;
        const bool isvol = v.kind == d3d9res::Kind::VolumeTexture;
        if (!(is2d || iscube || isvol)) return dummy;
        if ((want_dim == 2 && !is2d) || (want_dim == 3 && !iscube) || (want_dim == 4 && !isvol)) return dummy;
        ImgFastEntry& ife = img_fast[((va >> 4) ^ (va >> 12)) & 255];
        GpuImage* imp = (ife.va == va) ? ife.im : nullptr;
        if (imp == nullptr) {
            imp = &images[va];
            ife.va = va;
            ife.im = imp;
        }
        GpuImage& im = *imp;
        const bool is_rt_tex = (v.usage & 0x3) != 0;  // render target / depth stencil
        const uint32_t want_d = isvol ? std::max(v.depth, 1u) : 1u;
        uint32_t want_levels = v.levels ? v.levels : 1;
        {
            const uint32_t maxdim = std::max(v.width, std::max(v.height, want_d));
            uint32_t full = 1;
            while ((maxdim >> full) > 0) ++full;
            want_levels = std::min(want_levels, full);
        }
        const bool stale = im.img == VK_NULL_HANDLE || im.w != std::max(v.width, 1u) || im.h != std::max(v.height, 1u) ||
                           im.d != want_d || (!is_rt_tex && im.levels != want_levels) ||
                           im.d3d_format != v.format || im.kind != static_cast<uint32_t>(v.kind);
        if (stale) {
            retire_image(im);
            if (!make_image(im, v, static_cast<uint32_t>(v.kind), false)) {
                retire_image(im);
                ++g_stats.tex_dummy;
                return dummy;
            }
        }
        if (!is_rt_tex) {
            if (im.gen != v.dirty_generation) {
                upload_texture(im, va, v);
                im.gen = v.dirty_generation;
                im.cpu_gen = v.cpu_generation;
            }
        } else if (im.cpu_gen != v.cpu_generation) {
            // CPU wrote a new copy into an RT texture (StretchRect/UpdateTexture/
            // ColorFill/LockRect): upload it so the GPU does not keep stale data.
            upload_texture(im, va, v);
            im.gen = v.dirty_generation;
            im.cpu_gen = v.cpu_generation;
        }
        im.last_frame = frame_no;
        return &im;
    }

    // Render target / depth image for a surface pointer. Unknown pointers use `bb`.
    GpuImage* get_target(uint64_t surf_va, bool depth, uint32_t fallback_w, uint32_t fallback_h) {
        if (!depth && last_rt_frame == frame_no && last_rt_va == surf_va && last_rt_img != nullptr &&
            last_rt_img->img != VK_NULL_HANDLE && (surf_va != 0 || (fallback_w == last_rt_fw && fallback_h == last_rt_fh))) {
            return last_rt_img;
        }
        if (depth && last_rt_frame == frame_no && last_zs_va == surf_va && last_zs_img != nullptr &&
            last_zs_img->img != VK_NULL_HANDLE) {
            return last_zs_img;
        }
        d3d9res::ResourceView v;
        if (surf_va == 0 || !d3d9res::lookup(surf_va, &v)) {
            if (depth) return nullptr;
            if (bb.img == VK_NULL_HANDLE) {
                d3d9res::ResourceView bv;
                bv.format = 21;
                bv.width = fallback_w ? fallback_w : outlast::shims::render_size().w;
                bv.height = fallback_h ? fallback_h : outlast::shims::render_size().h;
                bv.levels = 1;
                bv.usage = 1;
                if (!make_image(bb, bv, 3, true)) {
                    retire_image(bb);
                    return nullptr;
                }
            }
            return &bb;
        }
        uint64_t key = surf_va;
        d3d9res::ResourceView owner = v;
        uint32_t kind = static_cast<uint32_t>(d3d9res::Kind::Surface);
        if (v.container != 0) {
            d3d9res::ResourceView cv;
            if (d3d9res::lookup(v.container, &cv)) {
                key = v.container;
                owner = cv;
                kind = static_cast<uint32_t>(cv.kind);
                if (owner.width == 0) owner.width = v.width;
            }
        }
        if (kind == static_cast<uint32_t>(d3d9res::Kind::Surface) || kind == static_cast<uint32_t>(d3d9res::Kind::Texture)) {
            kind = static_cast<uint32_t>(d3d9res::Kind::Texture);  // treat both as 2D
        } else {
            return nullptr;  // cube RT faces unsupported for now
        }
        owner.levels = 1;
        GpuImage& im = images[key];
        const FormatMap fm = map_format(owner.format);
        const bool stale = im.img == VK_NULL_HANDLE || im.w != std::max(owner.width, 1u) ||
                           im.h != std::max(owner.height, 1u) || im.d3d_format != owner.format || !im.can_rt ||
                           im.depth != depth || (fm.fmt != im.fmt);
        if (stale) {
            retire_image(im);
            if (!make_image(im, owner, kind, true) || im.att_view == VK_NULL_HANDLE) {
                retire_image(im);
                return nullptr;
            }
            ++g_stats.rt_created;
        }
        if (!depth && im.cpu_gen != owner.cpu_generation) {
            upload_texture(im, key, owner);
            im.gen = owner.dirty_generation;
            im.cpu_gen = owner.cpu_generation;
        }
        im.last_frame = frame_no;
        if (!depth) {
            last_rt_va = surf_va;
            last_rt_fw = fallback_w;
            last_rt_fh = fallback_h;
            last_rt_img = &im;
            last_rt_frame = frame_no;
        } else {
            last_zs_va = surf_va;
            last_zs_img = &im;
            last_rt_frame = frame_no;
        }
        return &im;
    }

    // ---- passes ---------------------------------------------------------------------------------------------
    void end_rendering() {
        if (!rendering) return;
        cmd_end_rendering(fs->cb_main);
        rendering = false;
        reset_cmd_state();
    }

    // Copy of a bound target so a draw can sample what it is also rendering to
    // (undefined in Vulkan, gives block noise on refraction/soft-particle surfaces).
    GpuImage* snapshot(GpuImage* src) {
        Snap& sn = snaps[src];
        if (sn.im.img == VK_NULL_HANDLE) {
            GpuImage& s = sn.im;
            VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
            ci.imageType = VK_IMAGE_TYPE_2D;
            ci.format = src->fmt;
            ci.extent = {src->w, src->h, 1};
            ci.mipLevels = 1;
            ci.arrayLayers = 1;
            ci.samples = VK_SAMPLE_COUNT_1_BIT;
            ci.tiling = VK_IMAGE_TILING_OPTIMAL;
            ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            if (vkCreateImage(dev, &ci, nullptr, &s.img) != VK_SUCCESS) return nullptr;
            VkMemoryRequirements mr;
            vkGetImageMemoryRequirements(dev, s.img, &mr);
            VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            ai.allocationSize = mr.size;
            ai.memoryTypeIndex = find_mem(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
            if (ai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(dev, &ai, nullptr, &s.mem) != VK_SUCCESS ||
                vkBindImageMemory(dev, s.img, s.mem, 0) != VK_SUCCESS) return nullptr;
            VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            vi.image = s.img;
            vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
            vi.format = src->fmt;
            vi.components = map_format(src->d3d_format).swz;
            vi.subresourceRange = {src->aspect, 0, 1, 0, 1};
            if (vkCreateImageView(dev, &vi, nullptr, &s.view) != VK_SUCCESS) return nullptr;
            s.fmt = src->fmt;
            s.w = src->w;
            s.h = src->h;
            s.aspect = src->aspect;
            s.stencil = src->stencil;
            sn.writes = src->writes - 1;
        }
        if (sn.im.view == VK_NULL_HANDLE) return nullptr;  // creation failed earlier
        if (sn.writes != src->writes) {
            end_rendering();
            barrier(fs->cb_main, *src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            barrier(fs->cb_main, sn.im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkImageCopy c{};
            c.srcSubresource = c.dstSubresource = {src->aspect, 0, 0, 1};
            c.extent = {src->w, src->h, 1};
            vkCmdCopyImage(fs->cb_main, src->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sn.im.img,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
            barrier(fs->cb_main, sn.im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            sn.writes = src->writes;
        }
        return &sn.im;
    }

    // Texture ready to be sampled by a draw into `color`/`depth` (may end the pass).
    GpuImage* prepare_texture(uint64_t va, uint32_t dim, GpuImage* color, GpuImage* depth) {
        GpuImage* t = get_texture(va, dim);
        if (__builtin_expect(white_textures(), 0) && dim == 2 && !t->can_rt && t != &dummy2d) return &dummywhite;
        if (__builtin_expect(flat_diffuse(), 0) && dim == 2 && !t->can_rt && t != &dummy2d &&
            !(t->w == 256 && t->h == 16))
            return &dummywhite;
        if (__builtin_expect(flat_cube(), 0) && dim == 3) return &dummycube;
        const bool need_clear = t->pc_color || t->pc_depth || t->pc_stencil;
        if (need_clear) {
            end_rendering();
            flush_clear(t);
        }
        if (__builtin_expect(t == color || t == depth, 0)) {
            if (GpuImage* s = snapshot(t)) return s;
        }
        if (__builtin_expect(t->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0)) {
            end_rendering();  // barriers are illegal inside a rendering pass
            barrier(fs->cb_main, *t, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
        return t;
    }

    void begin_rendering(GpuImage* color, GpuImage* depth, bool srgb = false) {
        srgb = srgb && color->att_view_srgb != VK_NULL_HANDLE;
        if (rendering && cur_color == color && cur_depth == depth && cur_srgb == srgb) return;
        end_rendering();
        barrier(fs->cb_main, *color, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        if (depth) barrier(fs->cb_main, *depth, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);

        VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        ca.imageView = srgb ? color->att_view_srgb : color->att_view;
        ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ca.loadOp = color->pc_color ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        std::memcpy(ca.clearValue.color.float32, color->pc_rgba, 16);
        color->pc_color = false;

        VkRenderingAttachmentInfo da{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        VkRenderingAttachmentInfo sa{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, {color->w, color->h}};
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &ca;
        if (depth) {
            da.imageView = depth->att_view;
            da.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            da.loadOp = depth->pc_depth ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
            da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            da.clearValue.depthStencil.depth = depth->pc_z;
            ri.pDepthAttachment = &da;
            if (depth->stencil) {
                sa = da;
                sa.loadOp = depth->pc_stencil ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
                sa.clearValue.depthStencil.stencil = depth->pc_s;
                ri.pStencilAttachment = &sa;
            }
            depth->pc_depth = depth->pc_stencil = false;
        }
        cmd_begin_rendering(fs->cb_main, &ri);
        rendering = true;
        cur_color = color;
        cur_depth = depth;
        cur_srgb = srgb;
        rt_w = color->w;
        rt_h = color->h;
        bound_pipeline = VK_NULL_HANDLE;
    }

    // Applies a pending clear on an image that never got a draw (clear-only pass).
    void flush_clear(GpuImage* im) {
        if (im == nullptr || !(im->pc_color || im->pc_depth || im->pc_stencil)) return;
        if (im->depth) {
            // depth-only clear without a draw: use a clear command
            end_rendering();
            barrier(fs->cb_main, *im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkClearDepthStencilValue dv{im->pc_z, im->pc_s};
            VkImageSubresourceRange r{full_aspect(*im), 0, 1, 0, 1};
            vkCmdClearDepthStencilImage(fs->cb_main, im->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &dv, 1, &r);
            im->pc_depth = im->pc_stencil = false;
            return;
        }
        end_rendering();
        barrier(fs->cb_main, *im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkClearColorValue cv;
        std::memcpy(cv.float32, im->pc_rgba, 16);
        VkImageSubresourceRange r{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(fs->cb_main, im->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1, &r);
        im->pc_color = false;
    }

    // ---- shaders / pipelines ------------------------------------------------------------------------------------
    ShaderMod* get_shader(uint64_t shader_va, bool vertex, uint32_t alpha_func, uint64_t known_hash = 0) {
        if (__builtin_expect(known_hash != 0, 1)) {
            ShaderFastEntry& se = shader_cache[((shader_va >> 4) ^ (alpha_func * 17u) ^ (vertex ? 131u : 0u)) & 255];
            if (__builtin_expect(se.va == shader_va && se.hash == known_hash && se.alpha_func == alpha_func &&
                                 se.vertex == vertex && se.sm != nullptr, 1)) {
                return se.sm->ok ? se.sm : nullptr;
            }
        }
        d3d9res::ResourceView v;
        if (!d3d9res::lookup(shader_va, &v) || v.code == nullptr || v.code_size < 8) return nullptr;
        const uint64_t key = v.code_hash ^ (static_cast<uint64_t>(alpha_func) << 56) ^ (vertex ? 0x5555ull : 0xAAAAull);
        auto it = shaders.find(key);
        if (it != shaders.end()) {
            ShaderFastEntry& se = shader_cache[((shader_va >> 4) ^ (alpha_func * 17u) ^ (vertex ? 131u : 0u)) & 255];
            se = {shader_va, v.code_hash, alpha_func, vertex, &it->second};
            return it->second.ok ? &it->second : nullptr;
        }
        ShaderMod& sm = shaders[key];
        sm3::Options opt;
        opt.alpha_func = alpha_func;
        std::vector<uint32_t> words(v.code_size / 4);
        std::memcpy(words.data(), v.code, words.size() * 4);
        // Debug probe: /sdcard/Outlast/probe.txt = "1" shows the composite's pixel-coordinate input as a
        // red/green gradient, "2" shows the scene sampled at v0/size with no post-processing.
        if (!vertex && (v.code_hash & 0xffffffffull) == 0x9a0bfab9ull) {
            static int probe_mode = -1;
            if (probe_mode < 0) {
                probe_mode = 0;
                if (FILE* pf = std::fopen("/sdcard/Outlast/probe.txt", "r")) {
                    const int ch = std::fgetc(pf);
                    probe_mode = (ch == '1') ? 1 : (ch == '2' ? 2 : 0);
                    std::fclose(pf);
                }
            }
            if (probe_mode != 0) {
                auto f2u = [](float f) { uint32_t u; std::memcpy(&u, &f, 4); return u; };
                const uint32_t kDst = 0x80000000u;
                words.clear();
                words.push_back(0xFFFF0300u);
                words.push_back(31u | (2u << 24)); words.push_back(0x80000000u | 5u | (2u << 16)); words.push_back(kDst | (1u << 28) | (3u << 16));   // dcl_texcoord2 v0.xy
                if (probe_mode == 2) { words.push_back(31u | (2u << 24)); words.push_back(0x80000000u | (2u << 27)); words.push_back(kDst | 0x20000000u | 0x800u | (0xFu << 16)); }  // dcl_2d s0
                words.push_back(81u | (5u << 24)); words.push_back(kDst | (2u << 28) | (0xFu << 16) | 0u);                                                            // def c0 = 1/1920,1/1080,0,1
                words.push_back(f2u(1.0f / 1920.0f)); words.push_back(f2u(1.0f / 1080.0f)); words.push_back(f2u(0.0f)); words.push_back(f2u(1.0f));
                words.push_back(81u | (5u << 24)); words.push_back(kDst | (2u << 28) | (0xFu << 16) | 1u);                                                            // def c1 = 0,0,0,1
                words.push_back(f2u(0.0f)); words.push_back(f2u(0.0f)); words.push_back(f2u(0.0f)); words.push_back(f2u(1.0f));
                if (probe_mode == 1) {
                    words.push_back(5u | (3u << 24)); words.push_back(kDst | 0x800u | (3u << 16)); words.push_back(kDst | (1u << 28) | (0xE4u << 16)); words.push_back(kDst | (2u << 28) | (0xE4u << 16));   // mul oC0.xy, v0, c0
                    words.push_back(1u | (2u << 24)); words.push_back(kDst | 0x800u | (0xCu << 16)); words.push_back(kDst | (2u << 28) | (0xE4u << 16) | 1u);                                  // mov oC0.zw, c1
                } else {
                    words.push_back(5u | (3u << 24)); words.push_back(kDst | (3u << 16)); words.push_back(kDst | (1u << 28) | (0xE4u << 16)); words.push_back(kDst | (2u << 28) | (0xE4u << 16));          // mul r0.xy, v0, c0
                    words.push_back(66u | (3u << 24)); words.push_back(kDst | (0xFu << 16) | 1u); words.push_back(kDst | (0xE4u << 16)); words.push_back(kDst | 0x20000000u | 0x800u | (0xE4u << 16));     // texld r1, r0, s0
                    words.push_back(1u | (2u << 24)); words.push_back(kDst | 0x800u | (0xFu << 16)); words.push_back(kDst | (0xE4u << 16) | 1u);                                                    // mov oC0, r1
                }
                words.push_back(0x0000FFFFu);
            }
        }
        sm3::translate(words.data(), words.size(), sm.info, opt);
        if (!sm.info.ok) {
            logf("shader translate failed %s hash=%016llx: %s", vertex ? "vs" : "ps",
                 (unsigned long long)v.code_hash, sm.info.error.c_str());
            return nullptr;
        }
        if (sm.info.packed_inputs) logf("ps %016llx uses packed input registers", (unsigned long long)v.code_hash);
        VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        ci.codeSize = sm.info.spirv.size() * 4;
        ci.pCode = sm.info.spirv.data();
        if (vkCreateShaderModule(dev, &ci, nullptr, &sm.mod) != VK_SUCCESS) {
            logf("vkCreateShaderModule failed for %016llx", (unsigned long long)v.code_hash);
            return nullptr;
        }
        sm.ok = true;
        ++g_stats.shaders;
        return &sm;
    }

    static VkFormat decl_format(uint32_t type) {
        switch (type) {
            case 0: return VK_FORMAT_R32_SFLOAT;
            case 1: return VK_FORMAT_R32G32_SFLOAT;
            case 2: return VK_FORMAT_R32G32B32_SFLOAT;
            case 3: return VK_FORMAT_R32G32B32A32_SFLOAT;
            case 4: return VK_FORMAT_B8G8R8A8_UNORM;
            case 5: return VK_FORMAT_R8G8B8A8_USCALED;
            case 6: return VK_FORMAT_R16G16_SSCALED;
            case 7: return VK_FORMAT_R16G16B16A16_SSCALED;
            case 8: return VK_FORMAT_R8G8B8A8_UNORM;
            case 9: return VK_FORMAT_R16G16_SNORM;
            case 10: return VK_FORMAT_R16G16B16A16_SNORM;
            case 11: return VK_FORMAT_R16G16_UNORM;
            case 12: return VK_FORMAT_R16G16B16A16_UNORM;
            case 13: return VK_FORMAT_A2B10G10R10_USCALED_PACK32;
            case 14: return VK_FORMAT_A2B10G10R10_SNORM_PACK32;
            case 15: return VK_FORMAT_R16G16_SFLOAT;
            case 16: return VK_FORMAT_R16G16B16A16_SFLOAT;
            default: return VK_FORMAT_UNDEFINED;
        }
    }

    struct Elem { uint32_t stream, offset, type, usage, index; };
    // D3DCOLOR texcoords 5+ are UE3's per-vertex lightmap coefficients.
    static bool is_vertex_light(const Elem& e) { return e.usage == 5 && e.index >= 5 && e.type == 4; }
    // UBYTE4 tangent (usage=6) / normal (usage=3) attributes.
    static bool is_ubyte4_tn(const Elem& e) { return (e.usage == 3 || e.usage == 6) && e.type == 5; }
    struct DeclCacheEntry {
        uint64_t va = 0;
        uint64_t hash = 0;
        uint32_t count = 0;
        Elem elems[32]{};
    };
    DeclCacheEntry decl_cache[256]{};

    static VkPrimitiveTopology topo(uint32_t t) {
        switch (t) {
            case 1: return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
            case 2: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
            case 3: return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
            case 4: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
            case 5: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
            case 6: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN;
            default: return VK_PRIMITIVE_TOPOLOGY_MAX_ENUM;
        }
    }
    static uint32_t vertex_count(uint32_t t, uint32_t prims) {
        switch (t) {
            case 1: return prims;
            case 2: return prims * 2;
            case 3: return prims + 1;
            case 4: return prims * 3;
            case 5: case 6: return prims + 2;
            default: return 0;
        }
    }

    static VkBlendFactor blend_factor(uint32_t f, bool src_side, bool* both) {
        *both = false;
        switch (f) {
            case 1: return VK_BLEND_FACTOR_ZERO;
            case 2: return VK_BLEND_FACTOR_ONE;
            case 3: return VK_BLEND_FACTOR_SRC_COLOR;
            case 4: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
            case 5: return VK_BLEND_FACTOR_SRC_ALPHA;
            case 6: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
            case 7: return VK_BLEND_FACTOR_DST_ALPHA;
            case 8: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
            case 9: return VK_BLEND_FACTOR_DST_COLOR;
            case 10: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
            case 11: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
            case 12: *both = true; return src_side ? VK_BLEND_FACTOR_SRC_ALPHA : VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
            case 13: *both = true; return src_side ? VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA : VK_BLEND_FACTOR_SRC_ALPHA;
            default: return VK_BLEND_FACTOR_ONE;
        }
    }
    static VkBlendOp blend_op(uint32_t op) {
        switch (op) {
            case 2: return VK_BLEND_OP_SUBTRACT;
            case 3: return VK_BLEND_OP_REVERSE_SUBTRACT;
            case 4: return VK_BLEND_OP_MIN;
            case 5: return VK_BLEND_OP_MAX;
            default: return VK_BLEND_OP_ADD;
        }
    }

    VkPipeline get_pipeline(const DrawRecord& rec, ShaderMod* vs, ShaderMod* ps, const Elem* elems,
                            uint32_t elem_count, const uint32_t* strides, GpuImage* color, GpuImage* depth,
                            uint32_t topology_d3d) {
        PKey k;
        std::memset(&k, 0, sizeof(k));
        k.vs = rec.vertex_shader_hash;
        k.ps = rec.pixel_shader_hash ^ (static_cast<uint64_t>(rec.rs.alpha_test_enable ? rec.rs.alpha_func : 0) << 56);
        k.decl = rec.vertex_declaration_hash;
        for (uint32_t i = 0; i < kMaxBindings; ++i) k.stride[i] = strides[i];
        k.topology = topology_d3d;
        const bool srgb_write = rec.rs.srgb_write_enable && color->att_view_srgb != VK_NULL_HANDLE;
        const VkFormat color_format = srgb_write ? srgb_of(color->fmt) : color->fmt;
        k.color_fmt = color_format;
        k.depth_fmt = depth ? depth->fmt : 0;
        const bool has_depth = depth != nullptr;
        k.zenable = has_depth && rec.rs.zenable ? 1 : 0;
        k.zwrite = has_depth && rec.rs.z_write_enable ? 1 : 0;
        k.zfunc = rec.rs.zfunc;
        k.cull = rec.rs.cull_mode;
        k.fill = rec.rs.fill_mode;
        k.blend = rec.rs.alpha_blend_enable;
        k.src = rec.rs.src_blend;
        k.dst = rec.rs.dest_blend;
        k.op = rec.rs.blend_op;
        k.cmask = rec.rs.color_write_enable & 0xF;
        if (rec.rs.separate_alpha_enable && rec.rs.alpha_blend_enable) {
            k.src_a = rec.rs.src_blend_alpha;
            k.dst_a = rec.rs.dest_blend_alpha;
            k.op_a = rec.rs.blend_op_alpha;
        }
        k.inst_mask = instance_mask(rec);
        k.stencil = (has_depth && depth->stencil && rec.rs.stencil_enable) ? 1 : 0;
        if (k.stencil) {
            k.sfail = rec.rs.stencil_fail;
            k.szfail = rec.rs.stencil_zfail;
            k.spass = rec.rs.stencil_pass;
            k.sfunc = rec.rs.stencil_func;
            if (rec.rs.two_sided_stencil) {
                k.two_sided = 1;
                k.cfail = rec.rs.ccw_stencil_fail;
                k.czfail = rec.rs.ccw_stencil_zfail;
                k.cpass = rec.rs.ccw_stencil_pass;
                k.cfunc = rec.rs.ccw_stencil_func;
            }
        }
        if (last_pkey_valid && std::memcmp(&k, &last_pkey, sizeof(k)) == 0) {
            for (uint32_t i = 0; i < 16; ++i) bind_map[i] = last_pipe_entry.bind_map[i];
            last_zero_binding = last_pipe_entry.zero_binding;
            return last_pipe_entry.pipe;
        }
        auto it = pipelines.find(k);
        if (it != pipelines.end()) {
            const PipeEntry& pe = it->second;
            last_pkey = k;
            last_pipe_entry = pe;
            last_pkey_valid = true;
            for (uint32_t i = 0; i < 16; ++i) bind_map[i] = pe.bind_map[i];
            last_zero_binding = pe.zero_binding;
            return pe.pipe;
        }

        // vertex input: map shader input registers to declaration elements
        std::array<VkVertexInputBindingDescription, kMaxBindings> binds{};
        std::array<VkVertexInputAttributeDescription, 16> attrs{};
        std::array<int, 16> stream_to_binding;
        stream_to_binding.fill(-1);
        uint32_t nb = 0, na = 0;
        bool need_zero = false;
        for (const sm3::IoDecl& in : vs->info.inputs) {
            const Elem* e = nullptr;
            for (uint32_t ei = 0; ei < elem_count; ++ei) {
                const Elem& c = elems[ei];
                if (c.usage == in.usage && c.index == in.index) { e = &c; break; }
            }
            VkVertexInputAttributeDescription a{};
            a.location = in.reg;
            if (e != nullptr && is_vertex_light(*e) && flat_light() && na < 16) {
                need_zero = true;
                a.binding = 0xFFFFFFFFu;  // patched below
                a.format = VK_FORMAT_R8G8B8A8_UNORM;
                a.offset = 128;
                attrs[na++] = a;
            } else if (e != nullptr && is_ubyte4_tn(*e) && flat_normals() && na < 16) {
                need_zero = true;
                a.binding = 0xFFFFFFFFu;  // patched below
                a.format = VK_FORMAT_R8G8B8A8_USCALED;
                a.offset = 160;
                attrs[na++] = a;
            } else if (e != nullptr && decl_format(e->type) != VK_FORMAT_UNDEFINED && e->stream < 16 && na < 16) {
                if (stream_to_binding[e->stream] < 0) {
                    stream_to_binding[e->stream] = static_cast<int>(nb);
                    binds[nb] = {nb, std::max(strides[e->stream], 1u),
                                 (k.inst_mask >> e->stream) & 1u ? VK_VERTEX_INPUT_RATE_INSTANCE
                                                                 : VK_VERTEX_INPUT_RATE_VERTEX};
                    ++nb;
                }
                a.binding = static_cast<uint32_t>(stream_to_binding[e->stream]);
                a.format = decl_format(e->type);
                a.offset = e->offset;
                {
                    const uint32_t size = e->type == 15 ? 4u : e->type == 1 ? 8u : 0u;
                    const uint32_t stride = strides[e->stream];
                    if (size != 0 && (e->usage == 5 || e->usage == 10) && stride >= size &&
                        e->offset >= stride && uv_fix_enabled())
                        a.offset = stride - size;
                }
                attrs[na++] = a;
            } else if (na < 16) {
                need_zero = true;
                a.binding = 0xFFFFFFFFu;  // patched below
                a.format = VK_FORMAT_R32G32B32A32_SFLOAT;
                a.offset = 0;
                attrs[na++] = a;
            }
        }
        if (need_zero) {
            const uint32_t zb = nb;
            binds[nb++] = {zb, 0, VK_VERTEX_INPUT_RATE_VERTEX};
            for (uint32_t i = 0; i < na; ++i)
                if (attrs[i].binding == 0xFFFFFFFFu) attrs[i].binding = zb;
        }
        VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        vi.vertexBindingDescriptionCount = nb;
        vi.pVertexBindingDescriptions = binds.data();
        vi.vertexAttributeDescriptionCount = na;
        vi.pVertexAttributeDescriptions = attrs.data();
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = topo(topology_d3d);
        VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vp.viewportCount = vp.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        // D3DFILLMODE: 1 = POINT, 2 = WIREFRAME, 3 = SOLID
        rs.polygonMode = (rec.rs.fill_mode == 2) ? VK_POLYGON_MODE_LINE : (rec.rs.fill_mode == 1 ? VK_POLYGON_MODE_POINT : VK_POLYGON_MODE_FILL);
        if (rs.polygonMode != VK_POLYGON_MODE_FILL && !has_fill_non_solid()) rs.polygonMode = VK_POLYGON_MODE_FILL;
        rs.cullMode = (rec.rs.cull_mode == 2) ? VK_CULL_MODE_FRONT_BIT : (rec.rs.cull_mode == 3 ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE);
        rs.frontFace = VK_FRONT_FACE_CLOCKWISE;
        rs.lineWidth = 1.0f;
        rs.depthBiasEnable = VK_TRUE;  // values are dynamic state
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        ds.depthTestEnable = k.zenable ? VK_TRUE : VK_FALSE;
        ds.depthWriteEnable = k.zwrite ? VK_TRUE : VK_FALSE;
        ds.depthCompareOp = static_cast<VkCompareOp>(
            std::clamp<uint32_t>((z_less_equal() && rec.rs.zfunc == 3) ? 4u : rec.rs.zfunc, 1, 8) - 1);
        if (k.stencil) {
            ds.stencilTestEnable = VK_TRUE;
            VkStencilOpState so{};
            so.failOp = static_cast<VkStencilOp>(std::clamp<uint32_t>(rec.rs.stencil_fail, 1, 8) - 1);
            so.depthFailOp = static_cast<VkStencilOp>(std::clamp<uint32_t>(rec.rs.stencil_zfail, 1, 8) - 1);
            so.passOp = static_cast<VkStencilOp>(std::clamp<uint32_t>(rec.rs.stencil_pass, 1, 8) - 1);
            so.compareOp = static_cast<VkCompareOp>(std::clamp<uint32_t>(rec.rs.stencil_func, 1, 8) - 1);
            ds.front = ds.back = so;
            if (k.two_sided) {  // front = clockwise (see frontFace), back = the D3D9 CCW states
                ds.back.failOp = static_cast<VkStencilOp>(std::clamp<uint32_t>(k.cfail, 1, 8) - 1);
                ds.back.depthFailOp = static_cast<VkStencilOp>(std::clamp<uint32_t>(k.czfail, 1, 8) - 1);
                ds.back.passOp = static_cast<VkStencilOp>(std::clamp<uint32_t>(k.cpass, 1, 8) - 1);
                ds.back.compareOp = static_cast<VkCompareOp>(std::clamp<uint32_t>(k.cfunc, 1, 8) - 1);
            }
        }
        VkPipelineColorBlendAttachmentState cba{};
        cba.blendEnable = rec.rs.alpha_blend_enable ? VK_TRUE : VK_FALSE;
        bool both_s = false, both_d = false;
        cba.srcColorBlendFactor = blend_factor(rec.rs.src_blend, true, &both_s);
        cba.dstColorBlendFactor = blend_factor(rec.rs.dest_blend, false, &both_d);
        if (both_s) cba.dstColorBlendFactor = blend_factor(rec.rs.src_blend, false, &both_d);
        cba.colorBlendOp = blend_op(rec.rs.blend_op);
        cba.srcAlphaBlendFactor = cba.srcColorBlendFactor;
        cba.dstAlphaBlendFactor = cba.dstColorBlendFactor;
        cba.alphaBlendOp = cba.colorBlendOp;
        if (k.src_a != 0) {
            bool bs = false, bd = false;
            cba.srcAlphaBlendFactor = blend_factor(k.src_a, true, &bs);
            cba.dstAlphaBlendFactor = blend_factor(k.dst_a, false, &bd);
            cba.alphaBlendOp = blend_op(k.op_a);
        }
        cba.colorWriteMask = rec.rs.color_write_enable & 0xF;
        VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cb.attachmentCount = 1;
        cb.pAttachments = &cba;
        const VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR,
                                      VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
                                      VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_DEPTH_BIAS};
        VkPipelineDynamicStateCreateInfo dsi{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        dsi.dynamicStateCount = 6;
        dsi.pDynamicStates = dyn;

        VkPipelineShaderStageCreateInfo st[2]{};
        st[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vs->mod, "main", nullptr};
        st[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, ps->mod, "main", nullptr};

        VkFormat cfmt = color_format;
        VkPipelineRenderingCreateInfo rci{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
        rci.colorAttachmentCount = 1;
        rci.pColorAttachmentFormats = &cfmt;
        if (has_depth) {
            rci.depthAttachmentFormat = depth->fmt;
            if (depth->stencil) rci.stencilAttachmentFormat = depth->fmt;
        }

        VkGraphicsPipelineCreateInfo gp{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        gp.pNext = &rci;
        gp.stageCount = 2;
        gp.pStages = st;
        gp.pVertexInputState = &vi;
        gp.pInputAssemblyState = &ia;
        gp.pViewportState = &vp;
        gp.pRasterizationState = &rs;
        gp.pMultisampleState = &ms;
        gp.pDepthStencilState = &ds;
        gp.pColorBlendState = &cb;
        gp.pDynamicState = &dsi;
        gp.layout = pl;
        VkPipeline pipe = VK_NULL_HANDLE;
        ++g_n_pipe;
        VkResult pipe_res;
        {
            NsAcc pa(g_ns_pipe);
            pipe_res = vkCreateGraphicsPipelines(dev, pcache, 1, &gp, nullptr, &pipe);
        }
        if (pipe_res != VK_SUCCESS) {
            logf("pipeline create failed vs=%016llx ps=%016llx", (unsigned long long)rec.vertex_shader_hash,
                 (unsigned long long)rec.pixel_shader_hash);
            pipe = VK_NULL_HANDLE;
        } else {
            ++g_stats.pipelines;
        }
        PipeEntry pe;
        pe.pipe = pipe;
        pe.zero_binding = need_zero ? static_cast<int8_t>(nb - 1) : static_cast<int8_t>(-1);
        for (uint32_t i = 0; i < 16; ++i) {
            pe.bind_map[i] = static_cast<int8_t>(stream_to_binding[i]);
            bind_map[i] = stream_to_binding[i];
        }
        last_zero_binding = pe.zero_binding;
        last_pkey = k;
        last_pipe_entry = pe;
        last_pkey_valid = true;
        pipelines.emplace(k, pe);
        return pipe;
    }

    // Bit per stream holding per-instance data (SetStreamSourceFreq).
    static uint32_t instance_mask(const DrawRecord& rec) {
        if ((rec.stream_freq[0] & 0x40000000u) == 0) return 0;  // not D3DSTREAMSOURCE_INDEXEDDATA
        uint32_t m = 0;
        for (uint32_t i = 1; i < 16; ++i)
            if (rec.stream_freq[i] & 0x80000000u) m |= 1u << i;  // D3DSTREAMSOURCE_INSTANCEDATA
        return m;
    }

    bool has_fill_non_solid() const { return true; }  // device enables it when supported; harmless otherwise

    std::array<int, 16> bind_map{};
    int last_zero_binding = -1;

    // ---- clear ---------------------------------------------------------------------------------------------------
    void on_clear(const ClearRecord& c) {
        if (!ready || disabled) return;
        if (!begin_frame()) return;
        ++g_stats.clears;
        const uint64_t rt = d3d9res::current_render_target(0);
        const uint64_t zs = d3d9res::current_depth_stencil();
        GpuImage* color = (c.flags & 1) ? get_target(rt, false, 0, 0) : nullptr;
        GpuImage* depth = (c.flags & 6) ? get_target(zs, true, 0, 0) : nullptr;
        const bool full = (c.rect_count == 0);
        if (color != nullptr) {
            if (full) {
                if (rendering && cur_color == color) end_rendering();  // restart the pass with CLEAR
                color->pc_color = true;
                ++color->writes;
                color->pc_rgba[0] = static_cast<float>((c.color >> 16) & 0xFF) / 255.0f;
                color->pc_rgba[1] = static_cast<float>((c.color >> 8) & 0xFF) / 255.0f;
                color->pc_rgba[2] = static_cast<float>(c.color & 0xFF) / 255.0f;
                color->pc_rgba[3] = static_cast<float>((c.color >> 24) & 0xFF) / 255.0f;
            } else {
                clear_rects(color, nullptr, c);
            }
        }
        if (depth != nullptr) {
            if (full) {
                if (rendering && cur_depth == depth) end_rendering();
                ++depth->writes;
                if (c.flags & 2) { depth->pc_depth = true; depth->pc_z = c.z; }
                if ((c.flags & 4) && depth->stencil) { depth->pc_stencil = true; depth->pc_s = c.stencil; }
            } else {
                clear_rects(nullptr, depth, c);
            }
        }
    }

    void clear_rects(GpuImage* color, GpuImage* depth, const ClearRecord& c) {
        GpuImage* col = color ? color : cur_color;
        GpuImage* dep = depth ? depth : cur_depth;
        if (col == nullptr) return;
        begin_rendering(col, dep, col == cur_color && cur_srgb);
        ++col->writes;
        if (dep) ++dep->writes;
        VkClearAttachment ca[2]{};
        uint32_t n = 0;
        if (color != nullptr) {
            ca[n].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            ca[n].colorAttachment = 0;
            ca[n].clearValue.color.float32[0] = static_cast<float>((c.color >> 16) & 0xFF) / 255.0f;
            ca[n].clearValue.color.float32[1] = static_cast<float>((c.color >> 8) & 0xFF) / 255.0f;
            ca[n].clearValue.color.float32[2] = static_cast<float>(c.color & 0xFF) / 255.0f;
            ca[n].clearValue.color.float32[3] = static_cast<float>((c.color >> 24) & 0xFF) / 255.0f;
            ++n;
        }
        if (depth != nullptr && dep != nullptr) {
            ca[n].aspectMask = ((c.flags & 2) ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) |
                               (((c.flags & 4) && dep->stencil) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
            ca[n].clearValue.depthStencil = {c.z, c.stencil};
            if (ca[n].aspectMask != 0) ++n;
        }
        if (n == 0) return;
        for (uint32_t i = 0; i < c.rect_count && i < d3d9rec::kClearRectMax; ++i) {
            const int32_t x0 = std::max(c.rects[i][0], 0), y0 = std::max(c.rects[i][1], 0);
            const int32_t x1 = std::min<int32_t>(c.rects[i][2], static_cast<int32_t>(rt_w));
            const int32_t y1 = std::min<int32_t>(c.rects[i][3], static_cast<int32_t>(rt_h));
            if (x1 <= x0 || y1 <= y0) continue;
            VkClearRect cr{};
            cr.rect = {{x0, y0}, {static_cast<uint32_t>(x1 - x0), static_cast<uint32_t>(y1 - y0)}};
            cr.layerCount = 1;
            vkCmdClearAttachments(fs->cb_main, n, ca, 1, &cr);
        }
    }

    // ---- draw ------------------------------------------------------------------------------------------------------------
    void on_draw(const DrawRecord& rec, const uint8_t* up_v, uint64_t up_v_bytes, const uint8_t* up_i,
                 uint64_t up_i_bytes) {
        if (!ready || disabled) return;
        if (!begin_frame()) return;
        ++g_stats.draws;
        ++frame_draw_idx;
        if (max_draw != 0 && frame_draw_idx > max_draw) return;
        const uint32_t sps = skip_ps_hash();
        if (__builtin_expect(sps != 0, 0) && static_cast<uint32_t>(rec.pixel_shader_hash & 0xffffffffu) == sps) return;

        const uint32_t topology_d3d = rec.primitive_type;
        if (topo(topology_d3d) == VK_PRIMITIVE_TOPOLOGY_MAX_ENUM) { ++g_stats.skip_topology; return; }
        const uint32_t vcount = vertex_count(topology_d3d, rec.primitive_count);
        if (vcount == 0) return;

        DeclCacheEntry& de = decl_cache[(rec.vertex_declaration >> 4) & 255];
        const Elem* elems = nullptr;
        uint32_t elem_count = 0;
        if (__builtin_expect(rec.decl_valid && de.va == rec.vertex_declaration &&
                             de.hash == rec.vertex_declaration_hash && rec.vertex_declaration_hash != 0, 1)) {
            elems = de.elems;
            elem_count = de.count;
        } else {
            d3d9res::ResourceView dv;
            if (!rec.decl_valid || !d3d9res::lookup(rec.vertex_declaration, &dv) || dv.code == nullptr) {
                ++g_stats.skip_no_decl;
                return;
            }
            for (uint64_t i = 0; i + 8 <= dv.code_size; i += 8) {
                const uint8_t* e = dv.code + i;
                uint16_t stream, offset;
                std::memcpy(&stream, e, 2);
                std::memcpy(&offset, e + 2, 2);
                if (stream == 0xFF) break;
                if (elem_count >= 32) break;
                de.elems[elem_count++] = {stream, offset, e[4], e[6], e[7]};
            }
            de.va = rec.vertex_declaration;
            de.hash = rec.vertex_declaration_hash;
            de.count = elem_count;
            elems = de.elems;
        }

        const uint32_t alpha_func = rec.rs.alpha_test_enable ? rec.rs.alpha_func : 0;
        ShaderMod* vs = get_shader(rec.vertex_shader, true, 0, rec.vertex_shader_hash);
        ShaderMod* ps = get_shader(rec.pixel_shader, false, alpha_func, rec.pixel_shader_hash);
        if (vs == nullptr || ps == nullptr) { ++g_stats.skip_shader; return; }

        // render target / depth
        GpuImage* color = get_target(rec.render_target, false, rec.rt_width, rec.rt_height);
        GpuImage* depth = rec.depth_valid ? get_target(rec.depth_surface, true, 0, 0) : nullptr;
        if (color == nullptr) { ++g_stats.skip_rt; return; }
        if (__builtin_expect(shadows_disabled(), 0) && color->d3d_format == 114 && color->w == color->h) return;
        if (depth != nullptr && (depth->w < color->w || depth->h < color->h)) depth = nullptr;

        // sampled textures must not be in attachment layout: prepare them first (may end the pass)
        GpuImage* tex[16] = {};
        GpuImage* vtex[4] = {};
        for (const sm3::SamplerDecl& s : ps->info.samplers) {
            if (s.reg >= 16) continue;
            tex[s.reg] = prepare_texture(rec.bound_samplers & (1u << s.reg) ? rec.textures[s.reg].texture : 0,
                                         s.dim, color, depth);
            if (__builtin_expect(flat_lightmap(), 0) && s.reg < 2 && s.dim == 2 &&
                static_cast<uint32_t>(rec.vertex_shader_hash) == 0x51ca3094u)
                tex[s.reg] = &dummywhite;
        }
        for (const sm3::SamplerDecl& s : vs->info.samplers) {
            if (s.reg < 4) vtex[s.reg] = prepare_texture(rec.vs_textures[s.reg], s.dim, color, depth);
        }

        // vertex / index data
        VkBuffer vb[16] = {};
        VkDeviceSize vb_off[16] = {};
        uint32_t strides[kMaxBindings] = {};
        VkBuffer ib = VK_NULL_HANDLE;
        VkDeviceSize ib_off = 0;
        const bool up = (rec.flags & d3d9rec::kDrawUsesUP) != 0;
        const bool indexed = rec.kind == static_cast<uint32_t>(d3d9rec::DrawKind::IndexedPrimitive) ||
                             rec.kind == static_cast<uint32_t>(d3d9rec::DrawKind::IndexedPrimitiveUp);
        if (up) {
            if (up_v == nullptr || up_v_bytes == 0 || (rec.flags & d3d9rec::kDrawUPDropped)) { ++g_stats.skip_vb; return; }
            const VkDeviceSize o = ring_alloc(up_v_bytes, 16);
            if (o == ~0ull) { ++g_stats.skip_ring; return; }
            std::memcpy(fs->ring_map + o, up_v, up_v_bytes);
            vb[0] = fs->ring;
            vb_off[0] = o;
            strides[0] = rec.up_stride;
            if (indexed) {
                if (up_i == nullptr || up_i_bytes == 0) { ++g_stats.skip_vb; return; }
                const VkDeviceSize io = ring_alloc(up_i_bytes, 16);
                if (io == ~0ull) { ++g_stats.skip_ring; return; }
                std::memcpy(fs->ring_map + io, up_i, up_i_bytes);
                ib = fs->ring;
                ib_off = io;
            }
        } else {
            for (uint32_t ei = 0; ei < elem_count; ++ei) {
                const Elem& e = elems[ei];
                if (e.stream >= 16 || vb[e.stream] != VK_NULL_HANDLE) continue;
                const d3d9rec::VertexStreamRecord& s = rec.streams[e.stream];
                if (!s.valid) { ++g_stats.skip_vb; return; }
                VkDeviceSize boff = 0;
                vb[e.stream] = get_buffer(s.buffer, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, boff);
                if (vb[e.stream] == VK_NULL_HANDLE) { ++g_stats.skip_vb; return; }
                vb_off[e.stream] = boff + s.offset;
                strides[e.stream] = s.stride;
            }
            if (indexed) {
                if (!rec.index_buffer_valid) { ++g_stats.skip_vb; return; }
                ib = get_buffer(rec.index_buffer, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, ib_off);
                if (ib == VK_NULL_HANDLE) { ++g_stats.skip_vb; return; }
            }
        }

        if (!up && indexed) {
            static uint32_t lines = 0;
            for (uint32_t ei = 0; lines < 80 && ei < elem_count; ++ei) {
                const Elem& e = elems[ei];
                if (!is_vertex_light(e) || e.stream >= 16) continue;
                const d3d9rec::VertexStreamRecord& s = rec.streams[e.stream];
                d3d9res::ResourceView bv;
                if (!d3d9res::lookup(s.buffer, &bv)) break;
                const int64_t end = static_cast<int64_t>(s.offset) +
                    (static_cast<int64_t>(static_cast<int32_t>(rec.base_vertex)) + rec.min_vertex + rec.num_vertices) * s.stride;
                const bool bad = s.stride == 0 || end > static_cast<int64_t>(bv.size_bytes);
                if (bad || lines < 30) {
                    ++lines;
                    logf("lightstream %s s%u stride=%u off=%u end=%lld size=%llu baseV=%d minV=%u numV=%u freq=%08x",
                         bad ? "BAD" : "ok", e.stream, s.stride, s.offset, static_cast<long long>(end),
                         static_cast<unsigned long long>(bv.size_bytes), static_cast<int>(rec.base_vertex),
                         rec.min_vertex, rec.num_vertices, rec.stream_freq[e.stream]);
                }
                break;
            }
        }

        // pipeline (also populates bind_map and last_zero_binding)
        VkPipeline pipe = get_pipeline(rec, vs, ps, elems, elem_count, strides, color, depth, topology_d3d);
        if (pipe == VK_NULL_HANDLE) { ++g_stats.skip_pipeline; return; }

        // constants (before the pass starts so ring allocations cannot fail mid-pass)
        VkDeviceSize vs_o = 0, ps_o = 0;
        if (!upload_constants(false, rec.vs_const_generation, vs->info, vs_o) ||
            !upload_constants(true, rec.ps_const_generation, ps->info, ps_o)) {
            ++g_stats.skip_ring;
            return;
        }

        begin_rendering(color, depth, rec.rs.srgb_write_enable != 0);
        ++color->writes;
        if (depth && (rec.rs.z_write_enable || rec.rs.stencil_enable)) ++depth->writes;
        last_color = color;
        frame_drew = true;
        if (color->drawn_frame != frame_no) {
            color->drawn_frame = frame_no;
            color->drawn_count = 1;
            used_colors.push_back(color);
        } else {
            ++color->drawn_count;
        }
        VkCommandBuffer cb = fs->cb_main;
        if (__builtin_expect(diag_enabled(), 0) && (frame_no == 30 || frame_no == 100) && color->w != 768 && color->drawn_count <= 30 && trace_lines < 900) {
            ++trace_lines;
            char line[640];
            int o = std::snprintf(line, sizeof(line),
                                  "d#%u tgt=%ux%u/f%u n=%u ps=%08llx vs=%08llx blend=%u/%u/%u/%u zt=%u zw=%u cw=%x tex:",
                                  frame_draw_idx, color->w, color->h, color->d3d_format, color->drawn_count,
                                  (unsigned long long)(rec.pixel_shader_hash & 0xffffffffu),
                                  (unsigned long long)(rec.vertex_shader_hash & 0xffffffffu),
                                  rec.rs.alpha_blend_enable, rec.rs.src_blend, rec.rs.dest_blend, rec.rs.blend_op,
                                  rec.rs.zenable, rec.rs.z_write_enable, rec.rs.color_write_enable);
            for (uint32_t r = 0; r < 16 && o > 0 && o < 480; ++r) {
                if (tex[r] == nullptr) continue;
                const GpuImage* t = tex[r];
                o += std::snprintf(line + o, sizeof(line) - o, " s%u=%ux%u/f%u%s", r, t->w, t->h, t->d3d_format,
                                   t->drawn_frame == frame_no ? "/RT" : "");
            }
            const uint32_t nreg = std::min<uint32_t>(ps->info.max_f_const, 6u);
            if (o > 0 && o < 520) o += std::snprintf(line + o, sizeof(line) - o, " c:");
            for (uint32_t r = 0; r < nreg && o > 0 && o < 600; ++r) {
                const float* f = reinterpret_cast<const float*>(fs->ring_map + ps_o) + r * 4;
                o += std::snprintf(line + o, sizeof(line) - o, " [%.3g %.3g %.3g %.3g]", f[0], f[1], f[2], f[3]);
            }
            logf("%s", line);
            bool sg_log = false;
            if (color->w == outlast::shims::render_size().w && color->d3d_format == 113) {
                // first 3 draws of every distinct vertex shader per traced frame (cap 60 lines)
                static std::unordered_map<uint32_t, int> sg_seen;
                static uint64_t sg_frame = ~0ull;
                static int sg_total = 0;
                if (sg_frame != frame_no) { sg_seen.clear(); sg_total = 0; sg_frame = frame_no; }
                if (sg_total < 60 && ++sg_seen[static_cast<uint32_t>(rec.vertex_shader_hash)] <= 3) { sg_log = true; ++sg_total; }
            }
            if (sg_log) {
                // scene geometry probe: decl, raw vertices, VS constants, viewport
                char lg[1500];
                int w5 = std::snprintf(lg, sizeof(lg), "  scenegeo vs=%08x ps=%08x kind=%u prim=%u cnt=%u baseV=%d minV=%u numV=%u startI=%u vp=%d,%d %dx%d decl:",
                                       static_cast<uint32_t>(rec.vertex_shader_hash & 0xffffffffu), static_cast<uint32_t>(rec.pixel_shader_hash & 0xffffffffu),
                                       rec.kind, rec.primitive_type, rec.primitive_count, static_cast<int>(rec.base_vertex), rec.min_vertex, rec.num_vertices, rec.start_index,
                                       rec.viewport_x, rec.viewport_y, rec.viewport_width, rec.viewport_height);
                for (uint32_t ei = 0; ei < elem_count && w5 < 300; ++ei)
                    w5 += std::snprintf(lg + w5, sizeof(lg) - w5, " [s%u o%u t%u u%u i%u]", elems[ei].stream, elems[ei].offset, elems[ei].type, elems[ei].usage, elems[ei].index);
                const uint8_t* vd2 = nullptr;
                uint32_t vstr2 = up ? rec.up_stride : rec.streams[0].stride;
                if (up) vd2 = up_v;
                else if (rec.streams[0].valid) {
                    d3d9res::ResourceView bv2;
                    if (d3d9res::lookup(rec.streams[0].buffer, &bv2) && bv2.data != nullptr) vd2 = bv2.data + rec.streams[0].offset;
                }
                if (vd2 != nullptr && vstr2 >= 4 && vstr2 <= 128) {
                    w5 += std::snprintf(lg + w5, sizeof(lg) - w5, " stride=%u v0+v1 hex:", vstr2);
                    const uint32_t first = up ? 0 : rec.start_vertex;
                    for (uint32_t k = 0; k < 2u * vstr2 && w5 < 700; ++k) w5 += std::snprintf(lg + w5, sizeof(lg) - w5, "%02x", vd2[static_cast<size_t>(first) * vstr2 + k]);
                }
                w5 += std::snprintf(lg + w5, sizeof(lg) - w5, " vsc:");
                const uint32_t nv = std::min<uint32_t>(vs->info.max_f_const, 12u);
                for (uint32_t r = 0; r < nv && w5 < 1400; ++r) {
                    const float* f = reinterpret_cast<const float*>(fs->ring_map + vs_o) + r * 4;
                    w5 += std::snprintf(lg + w5, sizeof(lg) - w5, " c%u[%.4g %.4g %.4g %.4g]", r, f[0], f[1], f[2], f[3]);
                }
                logf("%s", lg);
            }
            const uint32_t ph = static_cast<uint32_t>(rec.pixel_shader_hash & 0xffffffffu);
            if (ph == 0xc3d811e1u || ph == 0x9a0bfab9u || ph == 0xb28d34ddu || ph == 0x97da0fe9u) {
                char l2[1300];
                int q = std::snprintf(l2, sizeof(l2), "  geo ps=%08x prim=%u cnt=%u kind=%u startV=%u baseV=%d startI=%u idxfmt=%u up=%d vp=%d,%d %dx%d z=%g..%g c0-15:",
                                      ph, rec.primitive_type, rec.primitive_count, rec.kind, rec.start_vertex,
                                      static_cast<int>(rec.base_vertex), rec.start_index, rec.index_buffer_format,
                                      up ? 1 : 0, rec.viewport_x, rec.viewport_y, rec.viewport_width,
                                      rec.viewport_height, rec.viewport_min_z, rec.viewport_max_z);
                const uint32_t nr = std::min<uint32_t>(ps->info.max_f_const, 16u);
                for (uint32_t r = 0; r < nr && q > 0 && q < 900; ++r) {
                    const float* f = reinterpret_cast<const float*>(fs->ring_map + ps_o) + r * 4;
                    q += std::snprintf(l2 + q, sizeof(l2) - q, " c%u[%.3g %.3g %.3g %.3g]", r, f[0], f[1], f[2], f[3]);
                }
                const uint8_t* vd = nullptr;
                uint32_t vstride = up ? rec.up_stride : rec.streams[0].stride;
                if (up) {
                    vd = up_v;
                } else if (rec.streams[0].valid) {
                    d3d9res::ResourceView bv;
                    if (d3d9res::lookup(rec.streams[0].buffer, &bv) && bv.data != nullptr)
                        vd = bv.data + rec.streams[0].offset;
                }
                if (vd != nullptr && vstride >= 8 && vstride <= 256) {
                    q += std::snprintf(l2 + q, sizeof(l2) - q, " stride=%u verts:", vstride);
                    for (uint32_t v = 0; v < 6 && q < 1250; ++v) {
                        const float* f = reinterpret_cast<const float*>(vd + static_cast<size_t>(v + (up ? 0 : rec.start_vertex)) * vstride);
                        q += std::snprintf(l2 + q, sizeof(l2) - q, " (%.3g %.3g %.3g %.3g)", f[0], f[1], f[2], f[3 < vstride / 4 ? 3 : 2]);
                    }
                }
                logf("%s", l2);
                if (ph == 0x9a0bfab9u && up_v != nullptr) {
                    char l4[1300];
                    int w4 = std::snprintf(l4, sizeof(l4), "  composite decl:");
                    for (uint32_t ei = 0; ei < elem_count && w4 < 400; ++ei)
                        w4 += std::snprintf(l4 + w4, sizeof(l4) - w4, " [s%u off%u type%u use%u idx%u]", elems[ei].stream, elems[ei].offset, elems[ei].type, elems[ei].usage, elems[ei].index);
                    w4 += std::snprintf(l4 + w4, sizeof(l4) - w4, " upbytes=%llu stride=%u verts(all floats):", static_cast<unsigned long long>(up_v_bytes), rec.up_stride);
                    const float* vf = reinterpret_cast<const float*>(up_v);
                    for (uint64_t k = 0; k < up_v_bytes / 4 && k < 32 && w4 < 900; ++k) w4 += std::snprintf(l4 + w4, sizeof(l4) - w4, " %.4g", vf[k]);
                    w4 += std::snprintf(l4 + w4, sizeof(l4) - w4, " vsc:");
                    for (uint32_t r = 0; r < 12 && w4 < 1250; ++r) {
                        const float* f = reinterpret_cast<const float*>(fs->ring_map + vs_o) + r * 4;
                        w4 += std::snprintf(l4 + w4, sizeof(l4) - w4, " c%u[%.4g %.4g %.4g %.4g]", r, f[0], f[1], f[2], f[3]);
                    }
                    logf("%s", l4);
                }
                if (ph == 0xc3d811e1u && (rec.bound_samplers & 1u)) {
                    d3d9res::ResourceView tv;
                    if (d3d9res::lookup(rec.textures[0].texture, &tv) && tv.data != nullptr && tv.size_bytes >= 64) {
                        char l3[400];
                        int w = std::snprintf(l3, sizeof(l3), "  lutsrc %ux%u fmt=%u first16px:", tv.width, tv.height, tv.format);
                        for (uint32_t i = 0; i < 16 && w < 380; ++i)
                            w += std::snprintf(l3 + w, sizeof(l3) - w, " %08x", *reinterpret_cast<const uint32_t*>(tv.data + i * 4));
                        logf("%s", l3);
                    }
                }
            }
        }

        if (pipe != bound_pipeline) {
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
            bound_pipeline = pipe;
        }

        // viewport / scissor
        const float vx = static_cast<float>(rec.viewport_x), vy = static_cast<float>(rec.viewport_y);
        float vw = static_cast<float>(rec.viewport_width), vh = static_cast<float>(rec.viewport_height);
        if (vw <= 0 || vh <= 0) { vw = static_cast<float>(color->w); vh = static_cast<float>(color->h); }
        VkViewport vp{vx, vy + vh, vw, -vh, rec.viewport_min_z, rec.viewport_max_z};
        if (!bound_vp_valid || std::memcmp(&bound_vp, &vp, sizeof(vp)) != 0) {
            vkCmdSetViewport(cb, 0, 1, &vp);
            bound_vp = vp;
            bound_vp_valid = true;
        }
        VkRect2D sc{{0, 0}, {color->w, color->h}};
        if (rec.rs.scissor_test_enable) {
            const int32_t x0 = std::clamp(rec.scissor[0], 0, static_cast<int32_t>(color->w));
            const int32_t y0 = std::clamp(rec.scissor[1], 0, static_cast<int32_t>(color->h));
            const int32_t x1 = std::clamp(rec.scissor[2], x0, static_cast<int32_t>(color->w));
            const int32_t y1 = std::clamp(rec.scissor[3], y0, static_cast<int32_t>(color->h));
            sc = {{x0, y0}, {static_cast<uint32_t>(x1 - x0), static_cast<uint32_t>(y1 - y0)}};
        }
        if (!bound_sc_valid || std::memcmp(&bound_sc, &sc, sizeof(sc)) != 0) {
            vkCmdSetScissor(cb, 0, 1, &sc);
            bound_sc = sc;
            bound_sc_valid = true;
        }
        if (rec.rs.stencil_enable && (!bound_stencil_valid || bound_sref != rec.rs.stencil_ref ||
                                      bound_smask != rec.rs.stencil_mask || bound_swmask != rec.rs.stencil_write_mask)) {
            vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, rec.rs.stencil_ref);
            vkCmdSetStencilCompareMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, rec.rs.stencil_mask);
            vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, rec.rs.stencil_write_mask);
            bound_sref = rec.rs.stencil_ref;
            bound_smask = rec.rs.stencil_mask;
            bound_swmask = rec.rs.stencil_write_mask;
            bound_stencil_valid = true;
        }

        // depth bias: D3D9 gives it in depth units, Vulkan in multiples of the format's resolution
        float d3d_bias = 0.0f, d3d_slope = 0.0f;
        std::memcpy(&d3d_bias, &rec.rs.depth_bias, 4);
        std::memcpy(&d3d_slope, &rec.rs.slope_scale_bias, 4);
        float bias = 0.0f;
        if (depth != nullptr && std::isfinite(d3d_bias)) {
            const float units = depth->fmt == VK_FORMAT_D16_UNORM ? 65536.0f
                                : (depth->fmt == VK_FORMAT_D24_UNORM_S8_UINT ? 16777216.0f : 8388608.0f);
            bias = d3d_bias * units;
        }
        if (!std::isfinite(d3d_slope)) d3d_slope = 0.0f;
        if (__builtin_expect(no_depth_bias(), 0)) { bias = 0.0f; d3d_slope = 0.0f; }
        if (!bound_bias_valid || bound_bias != bias || bound_slope != d3d_slope) {
            vkCmdSetDepthBias(cb, bias, 0.0f, d3d_slope);
            bound_bias = bias;
            bound_slope = d3d_slope;
            bound_bias_valid = true;
        }

        // push constants: half pixel (1/vp) and alpha ref
        float pc[4] = {1.0f / vw, 1.0f / vh, static_cast<float>(rec.rs.alpha_ref & 0xFF) / 255.0f, 0.0f};
        if (!bound_pc_valid || std::memcmp(bound_pc, pc, sizeof(pc)) != 0) {
            vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, pc);
            std::memcpy(bound_pc, pc, sizeof(pc));
            bound_pc_valid = true;
        }

        // vertex buffers
        for (uint32_t s = 0; s < 16; ++s) {
            const int b = bind_map[s];
            if (b < 0 || vb[s] == VK_NULL_HANDLE) continue;
            const VkDeviceSize o = vb_off[s];
            if (bound_vb[b] != vb[s] || bound_vb_off[b] != o) {
                vkCmdBindVertexBuffers(cb, static_cast<uint32_t>(b), 1, &vb[s], &o);
                bound_vb[b] = vb[s];
                bound_vb_off[b] = o;
            }
        }
        if (last_zero_binding >= 0 && (bound_vb[last_zero_binding] != zero_buf.buf || bound_vb_off[last_zero_binding] != 0)) {
            const VkDeviceSize z = 0;
            vkCmdBindVertexBuffers(cb, static_cast<uint32_t>(last_zero_binding), 1, &zero_buf.buf, &z);
            bound_vb[last_zero_binding] = zero_buf.buf;
            bound_vb_off[last_zero_binding] = 0;
        }

        // descriptors (skip push when UBO offsets and all bound image/sampler descriptors match the previous draw)
        VkDescriptorImageInfo ii[20];
        uint32_t dbind[20];
        uint32_t ni = 0;
        for (const sm3::SamplerDecl& s : ps->info.samplers) {
            if (s.reg >= 16) continue;
            GpuImage* t = tex[s.reg];
            dbind[ni] = 2 + s.reg;
            ii[ni] = {get_sampler(rec.samplers[s.reg]), (rec.samplers[s.reg].srgb && t->view_srgb) ? t->view_srgb : t->view,
                      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            ++ni;
        }
        for (const sm3::SamplerDecl& s : vs->info.samplers) {
            if (s.reg >= 4 || ni >= 20) continue;
            GpuImage* t = vtex[s.reg];
            dbind[ni] = 18 + s.reg;
            ii[ni] = {get_sampler(rec.vs_samplers[s.reg]), t->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            ++ni;
        }
        bool same_desc = bound_desc_valid && bound_vs_o == vs_o && bound_ps_o == ps_o && bound_desc_ni == ni;
        if (same_desc && ni > 0) {
            for (uint32_t k = 0; k < ni; ++k) {
                if (bound_desc_bindings[k] != dbind[k] ||
                    bound_desc_ii[k].sampler != ii[k].sampler ||
                    bound_desc_ii[k].imageView != ii[k].imageView ||
                    bound_desc_ii[k].imageLayout != ii[k].imageLayout) {
                    same_desc = false;
                    break;
                }
            }
        }
        if (!same_desc) {
            std::array<VkWriteDescriptorSet, 2 + 16 + 4> wr;
            VkDescriptorBufferInfo bi[2];
            uint32_t nw = 0;
            bi[0] = {fs->ring, vs_o, kUboBlockBytes};
            bi[1] = {fs->ring, ps_o, kUboBlockBytes};
            for (uint32_t i = 0; i < 2; ++i) {
                VkWriteDescriptorSet& w = wr[nw++];
                w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                w.pNext = nullptr;
                w.dstSet = VK_NULL_HANDLE;
                w.dstBinding = i;
                w.dstArrayElement = 0;
                w.descriptorCount = 1;
                w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
                w.pImageInfo = nullptr;
                w.pBufferInfo = &bi[i];
                w.pTexelBufferView = nullptr;
            }
            for (uint32_t k = 0; k < ni; ++k) {
                VkWriteDescriptorSet& w = wr[nw++];
                w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                w.pNext = nullptr;
                w.dstSet = VK_NULL_HANDLE;
                w.dstBinding = dbind[k];
                w.dstArrayElement = 0;
                w.descriptorCount = 1;
                w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                w.pImageInfo = &ii[k];
                w.pBufferInfo = nullptr;
                w.pTexelBufferView = nullptr;
            }
            cmd_push_desc(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, 0, nw, wr.data());
            bound_desc_valid = true;
            bound_vs_o = vs_o;
            bound_ps_o = ps_o;
            bound_desc_ni = ni;
            if (ni > 0) {
                std::memcpy(bound_desc_bindings, dbind, ni * sizeof(uint32_t));
                std::memcpy(bound_desc_ii, ii, ni * sizeof(VkDescriptorImageInfo));
            }
        }

        // draw
        if (indexed) {
            const VkIndexType it = (rec.kind == static_cast<uint32_t>(d3d9rec::DrawKind::IndexedPrimitiveUp)
                                        ? rec.index_format
                                        : rec.index_buffer_format) == 102
                                       ? VK_INDEX_TYPE_UINT32
                                       : VK_INDEX_TYPE_UINT16;
            if (bound_ib != ib || bound_ib_off != ib_off || bound_it != it) {
                vkCmdBindIndexBuffer(cb, ib, ib_off, it);
                bound_ib = ib;
                bound_ib_off = ib_off;
                bound_it = it;
            }
            const uint32_t instances = (!up && (rec.stream_freq[0] & 0x40000000u))
                                           ? std::max(rec.stream_freq[0] & 0x3FFFFFFFu, 1u) : 1u;
            vkCmdDrawIndexed(cb, vcount, instances, up ? 0 : rec.start_index,
                             up ? 0 : static_cast<int32_t>(rec.base_vertex), 0);
        } else {
            vkCmdDraw(cb, vcount, 1, up ? 0 : rec.start_vertex, 0);
        }

        // ui.txt: log every user-pointer draw (menu/HUD candidates) and draws to 8-bit screen targets.
        if (__builtin_expect(ui_log_left > 0, 0) &&
            (up || (color->w >= outlast::shims::render_size().w && color->d3d_format == 21))) {
            --ui_log_left;
            char line[900];
            int o = std::snprintf(line, sizeof(line),
                "ui f=%llu d#%u kind=%u tgt=%p %ux%u/f%u prim=%u n=%u ps=%08x vs=%08x blend=%u/%u/%u cw=%x cull=%u "
                "zt=%u zf=%u st=%u/%u sc=%u[%d %d %d %d] at=%u vp=%.0f,%.0f,%.0fx%.0f stride=%u decl:",
                static_cast<unsigned long long>(frame_no), frame_draw_idx, rec.kind, static_cast<void*>(color),
                color->w, color->h, color->d3d_format, rec.primitive_type, rec.primitive_count,
                static_cast<uint32_t>(rec.pixel_shader_hash), static_cast<uint32_t>(rec.vertex_shader_hash),
                rec.rs.alpha_blend_enable, rec.rs.src_blend, rec.rs.dest_blend, rec.rs.color_write_enable,
                rec.rs.cull_mode, rec.rs.zenable, rec.rs.zfunc, rec.rs.stencil_enable, rec.rs.stencil_func,
                rec.rs.scissor_test_enable, static_cast<int>(rec.scissor[0]), static_cast<int>(rec.scissor[1]),
                static_cast<int>(rec.scissor[2]), static_cast<int>(rec.scissor[3]), rec.rs.alpha_test_enable,
                rec.viewport_x * 1.0, rec.viewport_y * 1.0, rec.viewport_width * 1.0, rec.viewport_height * 1.0,
                up ? rec.up_stride : 0u);
            for (uint32_t ei = 0; ei < elem_count && o < 560; ++ei)
                o += std::snprintf(line + o, sizeof(line) - o, " %u.%u:s%uo%ut%u", elems[ei].usage, elems[ei].index,
                                   elems[ei].stream, elems[ei].offset, elems[ei].type);
            for (uint32_t r = 0; r < 16 && o < 640; ++r) {
                if (tex[r] == nullptr) continue;
                o += std::snprintf(line + o, sizeof(line) - o, " s%u=%ux%u/f%u", r, tex[r]->w, tex[r]->h,
                                   tex[r]->d3d_format);
            }
            if (up && up_v != nullptr && o < 660) {
                o += std::snprintf(line + o, sizeof(line) - o, " v0:");
                for (uint64_t b = 0; b + 4 <= up_v_bytes && b < 32 && o < 750; b += 4) {
                    uint32_t w;
                    std::memcpy(&w, up_v + b, 4);
                    o += std::snprintf(line + o, sizeof(line) - o, " %08x", w);
                }
            }
            const uint32_t vn = std::min<uint32_t>(vs->info.max_f_const, 4u);
            for (uint32_t r = 0; r < vn && o < 830; ++r) {
                const float* f = reinterpret_cast<const float*>(fs->ring_map + vs_o) + r * 4;
                o += std::snprintf(line + o, sizeof(line) - o, " [%.3g %.3g %.3g %.3g]", f[0], f[1], f[2], f[3]);
            }
            logf("%s", line);
        }

        if (__builtin_expect(picking, 0) && picks.size() < kPickMax &&
            color->w >= outlast::shims::render_size().w && vk_bpp(color->fmt) != 0 && vk_bpp(color->fmt) <= 16) {
            char line[900];
            int o = std::snprintf(line, sizeof(line), "ps=%08x vs=%08x blend=%u/%u/%u zt=%u zw=%u zf=%u st=%u decl:",
                                  static_cast<uint32_t>(rec.pixel_shader_hash), static_cast<uint32_t>(rec.vertex_shader_hash),
                                  rec.rs.alpha_blend_enable, rec.rs.src_blend, rec.rs.dest_blend, rec.rs.zenable,
                                  rec.rs.z_write_enable, rec.rs.zfunc, rec.rs.stencil_enable);
            for (uint32_t ei = 0; ei < elem_count && o < 450; ++ei)
                o += std::snprintf(line + o, sizeof(line) - o, " %u.%u:s%uo%ut%u/%u", elems[ei].usage, elems[ei].index,
                                   elems[ei].stream, elems[ei].offset, elems[ei].type,
                                   elems[ei].stream < 16 ? strides[elems[ei].stream] : 0u);
            if (o < 500) o += std::snprintf(line + o, sizeof(line) - o, " tex:");
            for (uint32_t r = 0; r < 16 && o < 640; ++r) {
                if (tex[r] == nullptr) continue;
                o += std::snprintf(line + o, sizeof(line) - o, " s%u=%ux%u/f%u%s", r, tex[r]->w, tex[r]->h,
                                   tex[r]->d3d_format, tex[r]->drawn_frame == frame_no ? "/RT" : "");
            }
            const uint32_t nreg = std::min<uint32_t>(ps->info.max_f_const, 10u);
            if (o < 660) o += std::snprintf(line + o, sizeof(line) - o, " c:");
            for (uint32_t r = 0; r < nreg && o < 830; ++r) {
                const float* f = reinterpret_cast<const float*>(fs->ring_map + ps_o) + r * 4;
                o += std::snprintf(line + o, sizeof(line) - o, " [%.3g %.3g %.3g %.3g]", f[0], f[1], f[2], f[3]);
            }
            const float cx = rec.viewport_width > 0 ? rec.viewport_x + rec.viewport_width * 0.5f : color->w * 0.5f;
            const float cy = rec.viewport_height > 0 ? rec.viewport_y + rec.viewport_height * 0.5f : color->h * 0.5f;
            // vertex shader constants c10..c15 (UV scale/bias) and the first vertex's UVs
            std::string extra = " vsc10:";
            const uint32_t vn = std::min<uint32_t>(vs->info.max_f_const, 16u);
            for (uint32_t r = 10; r < vn; ++r) {
                const float* f = reinterpret_cast<const float*>(fs->ring_map + vs_o) + r * 4;
                char t[96];
                std::snprintf(t, sizeof(t), " [%.5g %.5g %.5g %.5g]", f[0], f[1], f[2], f[3]);
                extra += t;
            }
            extra += " uv:";
            for (uint32_t ei = 0; !up && ei < elem_count; ++ei) {
                const Elem& e = elems[ei];
                if (e.type != 15 || (e.usage != 5 && e.usage != 10) || e.stream >= 16) continue;
                const d3d9rec::VertexStreamRecord& st = rec.streams[e.stream];
                d3d9res::ResourceView bv;
                if (!st.valid || !d3d9res::lookup(st.buffer, &bv) || bv.data == nullptr) continue;
                const int64_t at = static_cast<int64_t>(st.offset) + e.offset +
                    (static_cast<int64_t>(static_cast<int32_t>(rec.base_vertex)) + rec.min_vertex) * st.stride;
                if (at < 0 || at + 4 > static_cast<int64_t>(bv.size_bytes)) continue;
                uint16_t h[2];
                std::memcpy(h, bv.data + at, 4);
                auto half = [](uint16_t v) {
                    const int ex = (v >> 10) & 31, man = v & 1023;
                    const float m = ex == 0 ? std::ldexp(static_cast<float>(man), -24)
                                            : std::ldexp(static_cast<float>(man + 1024), ex - 25);
                    return (v & 0x8000) ? -m : m;
                };
                char t[80];
                std::snprintf(t, sizeof(t), " %u.%u=(%.4g,%.4g)", e.usage, e.index, half(h[0]), half(h[1]));
                extra += t;
            }
            VkBufferImageCopy c{};
            c.bufferOffset = picks.size() * 16ull;
            c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            c.imageOffset = {static_cast<int32_t>(std::min<float>(cx, color->w - 1.0f)),
                             static_cast<int32_t>(std::min<float>(cy, color->h - 1.0f)), 0};
            c.imageExtent = {1, 1, 1};
            end_rendering();
            barrier(cb, *color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            vkCmdCopyImageToBuffer(cb, color->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, pick_buf.buf, 1, &c);
            picks.push_back({color, static_cast<uint32_t>(color->fmt), frame_draw_idx, std::string(line) + extra});
        }
    }

    // Logs the draws of a picked frame that changed the middle pixel (last 80 changes).
    void finish_picks() {
        vkWaitForFences(dev, 1, &fs->fence, VK_TRUE, 2000000000ull);
        std::vector<std::string> out;
        std::unordered_map<GpuImage*, std::array<uint8_t, 16>> last;
        for (size_t i = 0; i < picks.size(); ++i) {
            const PickItem& p = picks[i];
            std::array<uint8_t, 16> v{};
            std::memcpy(v.data(), static_cast<const uint8_t*>(pick_buf.map) + i * 16, vk_bpp(static_cast<VkFormat>(p.fmt)));
            auto it = last.find(p.img);
            if (it != last.end() && it->second == v) continue;
            last[p.img] = v;
            float c[4];
            decode_vk_pixel(v.data(), static_cast<VkFormat>(p.fmt), c);
            char head[160];
            std::snprintf(head, sizeof(head), "d#%u rt=%ux%u/%p px=%.3g %.3g %.3g %.3g ", p.draw, p.img->w, p.img->h,
                          static_cast<void*>(p.img), c[0], c[1], c[2], c[3]);
            out.push_back(head + p.info);
        }
        const size_t first = out.size() > 80 ? out.size() - 80 : 0;
        logf("pick frame=%llu draws=%zu changed=%zu", static_cast<unsigned long long>(frame_no), picks.size(), out.size());
        for (size_t i = first; i < out.size(); ++i) logf("pick %s", out[i].c_str());
        picks.clear();
        picking = false;
    }

    void compute_binding_map(ShaderMod* vs, const Elem* elems, uint32_t elem_count) {
        // Must mirror the binding assignment in get_pipeline().
        bind_map.fill(-1);
        int nb = 0;
        bool need_zero = false;
        std::array<int, 16> s2b;
        s2b.fill(-1);
        uint32_t na = 0;
        for (const sm3::IoDecl& in : vs->info.inputs) {
            const Elem* e = nullptr;
            for (uint32_t ei = 0; ei < elem_count; ++ei) {
                const Elem& c = elems[ei];
                if (c.usage == in.usage && c.index == in.index) { e = &c; break; }
            }
            if (e != nullptr && ((is_vertex_light(*e) && flat_light()) || (is_ubyte4_tn(*e) && flat_normals())) && na < 16) {
                need_zero = true;
                ++na;
            } else if (e != nullptr && decl_format(e->type) != VK_FORMAT_UNDEFINED && e->stream < 16 && na < 16) {
                if (s2b[e->stream] < 0) s2b[e->stream] = nb++;
                ++na;
            } else if (na < 16) {
                need_zero = true;
                ++na;
            }
        }
        for (uint32_t i = 0; i < 16; ++i) bind_map[i] = s2b[i];
        last_zero_binding = need_zero ? nb : -1;
    }

    bool upload_constants(bool pixel, uint64_t gen, const sm3::Result& info, VkDeviceSize& out_off) {
        uint64_t& cgen = pixel ? ps_gen : vs_gen;
        VkDeviceSize& coff = pixel ? ps_off : vs_off;
        uint32_t& cbytes = pixel ? ps_bytes : vs_bytes;
        const uint32_t nf = std::min<uint32_t>(info.max_f_const, pixel ? 224u : 256u);
        const uint32_t need = info.uses_bool_int ? kUboBlockBytes : std::max(16u, nf * 16u);
        if (cgen == gen && cbytes >= need && coff != ~0ull) {
            out_off = coff;
            return true;
        }
        const VkDeviceSize o = ring_alloc(need, ubo_align);
        if (o == ~0ull || o + kUboBlockBytes > kRingSize) return false;
        uint8_t* base = fs->ring_map + o;
        int32_t ints[64];
        uint32_t bools[16];
        d3d9::device_copy_constants(pixel, nf, reinterpret_cast<float*>(base), info.uses_bool_int ? ints : nullptr,
                                    info.uses_bool_int ? bools : nullptr);
        if (info.uses_bool_int) {
            for (uint32_t i = 0; i < 16; ++i) {
                uint32_t* b4 = reinterpret_cast<uint32_t*>(base + 4096 + i * 16);
                b4[0] = bools[i];
                b4[1] = b4[2] = b4[3] = 0;
            }
            std::memcpy(base + 4096 + 256, ints, 256);
        }
        cgen = gen;
        coff = o;
        cbytes = need;
        out_off = o;
        return true;
    }

    // ---- present ------------------------------------------------------------------------------------------------------------
    bool do_present() {
        if (!ready || disabled) return false;
        ++g_stats.presents;
        if (!frame_open && !begin_frame()) return false;
        // Present the real current render target 0 when it was drawn this frame.
        // It may differ from last_color when extra targets were drawn after it.
        GpuImage* src = nullptr;
        const uint64_t rt0 = d3d9res::current_render_target(0);
        if (rt0 != 0) {
            uint64_t key = rt0;
            d3d9res::ResourceView rv;
            if (d3d9res::lookup(rt0, &rv) && rv.container != 0) key = rv.container;
            auto it = images.find(key);
            if (it != images.end() && it->second.img != VK_NULL_HANDLE && !it->second.depth &&
                it->second.drawn_frame == frame_no) {
                src = &it->second;
            }
        }
        if (src == nullptr) src = last_color;
        if (src == nullptr && prev_present != nullptr && prev_present->img != VK_NULL_HANDLE) src = prev_present;
        if (src == nullptr && bb.img != VK_NULL_HANDLE) src = &bb;
        if (src == nullptr) {
            abandon_frame();
            return false;
        }
        presented_img = src;
        if (__builtin_expect(ui_log_left > 0, 0))
            logf("ui f=%llu presented tgt=%p", static_cast<unsigned long long>(frame_no), static_cast<void*>(src));
        end_rendering();
        flush_clear(src);
        uint32_t idx = 0;
        VkImage sw = VK_NULL_HANDLE;
        VkExtent2D ext{};
        if (!be->acquire_external(idx, sw, ext)) {
            abandon_frame();
            return false;
        }
        VkCommandBuffer cb = fs->cb_main;
        const bool dump = diag_enabled() && (frame_no == 100 || frame_no == 150 || frame_no == 200 || frame_no == 300 || frame_no == 500 ||
                                             frame_no == 1000 || frame_no == 1250 || frame_no == 1500);
        if (dump) record_dumps(cb);
        barrier(cb, *src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = sw;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                             nullptr, 1, &b);
        VkClearColorValue black{};
        VkImageSubresourceRange rng{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(cb, sw, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &rng);
        // aspect-fit blit
        const float sa = static_cast<float>(src->w) / static_cast<float>(src->h);
        const float da = static_cast<float>(ext.width) / static_cast<float>(ext.height);
        int32_t dw = static_cast<int32_t>(ext.width), dh = static_cast<int32_t>(ext.height), dx = 0, dy = 0;
        if (da > sa) { dw = static_cast<int32_t>(static_cast<float>(ext.height) * sa); dx = (static_cast<int32_t>(ext.width) - dw) / 2; }
        else { dh = static_cast<int32_t>(static_cast<float>(ext.width) / sa); dy = (static_cast<int32_t>(ext.height) - dh) / 2; }
        VkImageBlit blit{};
        blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.srcOffsets[1] = {static_cast<int32_t>(src->w), static_cast<int32_t>(src->h), 1};
        blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.dstOffsets[0] = {dx, dy, 0};
        blit.dstOffsets[1] = {dx + dw, dy + dh, 1};
        vkCmdBlitImage(cb, src->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sw, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                       &blit, VK_FILTER_LINEAR);
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = 0;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0,
                             nullptr, 1, &b);
        // Make the upload writes visible to the draws (same submission, upload buffer first).
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
        vkCmdPipelineBarrier(fs->cb_up, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb,
                             0, nullptr, 0, nullptr);
        vkEndCommandBuffer(fs->cb_up);
        vkEndCommandBuffer(fs->cb_main);
        const VkCommandBuffer cbs[2] = {fs->cb_up, fs->cb_main};
        const bool ok = be->submit_present_external(idx, cbs, 2, fs->fence);
        fs->submitted = ok;
        if (dump && ok) finish_dumps();
        if (picking && ok) finish_picks();
        if (!ok) {
            // fence never signalled: avoid waiting on it forever
            fs->submitted = false;
        }
        frame_open = false;
        prev_present = src;
        ++frame_no;
        g_real_presents.fetch_add(1, std::memory_order_relaxed);
        if (g_stats.presents == 1 || g_stats.presents % 60 == 0) log_stats();
        return ok;
    }

    void record_dumps(VkCommandBuffer cb) {
        dumps.clear();
        std::vector<GpuImage*> order;
        if (presented_img != nullptr) order.push_back(presented_img);  // always first
        for (GpuImage* u : used_colors)
            if (u != presented_img) order.push_back(u);
        for (GpuImage* im : order) {
            if (dumps.size() >= 16 || im->img == VK_NULL_HANDLE || im->depth) continue;
            const uint32_t bpp = vk_bpp(im->fmt);
            if (bpp == 0) continue;
            DumpItem d{};
            d.w = im->w;
            d.h = im->h;
            d.fmt = im->fmt;
            d.d3dfmt = im->d3d_format;
            d.img = im;
            d.draws = (im->drawn_frame == frame_no) ? im->drawn_count : 0;
            d.presented = (im == presented_img);
            if (!make_buffer(static_cast<VkDeviceSize>(d.w) * d.h * bpp, VK_BUFFER_USAGE_TRANSFER_DST_BIT, d.buf, true)) {
                retire_buffer(d.buf);
                continue;
            }
            barrier(cb, *im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            VkBufferImageCopy c{};
            c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            c.imageExtent = {d.w, d.h, 1};
            vkCmdCopyImageToBuffer(cb, im->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d.buf.buf, 1, &c);
            dumps.push_back(d);
        }
    }

    void finish_dumps() {
        vkWaitForFences(dev, 1, &fs->fence, VK_TRUE, 2000000000ull);
        uint32_t n = 0;
        for (DumpItem& d : dumps) {
            const uint8_t* px = static_cast<const uint8_t*>(d.buf.map);
            const VkFormat vf = static_cast<VkFormat>(d.fmt);
            const uint32_t sbpp = vk_bpp(vf);
            const bool hdr = is_float_vk(vf);
            const uint32_t step = d.w >= 1000 ? 4 : 1;
            const uint32_t ow = d.w / step, oh = d.h / step;
            uint32_t maxc = 0, lit = 0, nonfinite = 0;
            double cell[4][8][4] = {};
            uint32_t cellN[4][8] = {};
            static double art[36][64];
            static uint32_t artN[36][64];
            std::memset(art, 0, sizeof(art));
            std::memset(artN, 0, sizeof(artN));
            std::vector<uint8_t> out(static_cast<size_t>(ow) * oh * 4);
            for (uint32_t y = 0; y < oh; ++y) {
                for (uint32_t x = 0; x < ow; ++x) {
                    const uint8_t* p = px + (static_cast<size_t>(y * step) * d.w + x * step) * sbpp;
                    float rgba[4];
                    decode_vk_pixel(p, vf, rgba);
                    {
                        const uint32_t cy = std::min(3u, y * 4 / oh), cx = std::min(7u, x * 8 / ow);
                        bool bad = false;
                        for (int k = 0; k < 4; ++k)
                            if (!std::isfinite(rgba[k])) bad = true;
                        if (bad) {
                            ++nonfinite;
                        } else {
                            {
                                const uint32_t ay = std::min(35u, y * 36 / oh), ax = std::min(63u, x * 64 / ow);
                                art[ay][ax] += (rgba[0] + rgba[1] + rgba[2]) / 3.0;
                                ++artN[ay][ax];
                            }
                            for (int k = 0; k < 4; ++k) cell[cy][cx][k] += rgba[k];
                            ++cellN[cy][cx];
                        }
                    }
                    if (hdr) {
                        for (int k = 0; k < 3; ++k) {
                            float v = rgba[k];
                            if (!(v > 0.0f)) v = 0.0f;
                            rgba[k] = v / (1.0f + v);  // simple HDR tone map
                        }
                    }
                    uint8_t* o = &out[(static_cast<size_t>(y) * ow + x) * 4];
                    o[0] = u8c(rgba[2]);
                    o[1] = u8c(rgba[1]);
                    o[2] = u8c(rgba[0]);
                    o[3] = 255;
                    const uint32_t m = std::max(o[0], std::max(o[1], o[2]));
                    maxc = std::max(maxc, m);
                    if (m > 8) ++lit;
                }
            }
            char path[160];
            std::snprintf(path, sizeof(path), "/sdcard/Outlast/frame%llu_rt%u_%ux%u.bmp", (unsigned long long)frame_no, n, d.w, d.h);
            if (FILE* f = std::fopen(path, "wb")) {
                uint8_t hdr[54] = {'B', 'M'};
                const uint32_t fsz = 54 + static_cast<uint32_t>(out.size());
                std::memcpy(hdr + 2, &fsz, 4);
                const uint32_t off = 54, dib = 40, planes_bpp = (32u << 16) | 1u;
                const int32_t bw = static_cast<int32_t>(ow), bh = -static_cast<int32_t>(oh);
                std::memcpy(hdr + 10, &off, 4);
                std::memcpy(hdr + 14, &dib, 4);
                std::memcpy(hdr + 18, &bw, 4);
                std::memcpy(hdr + 22, &bh, 4);
                std::memcpy(hdr + 26, &planes_bpp, 4);
                std::fwrite(hdr, 1, 54, f);
                std::fwrite(out.data(), 1, out.size(), f);
                std::fclose(f);
            }
            logf("dump frame=%llu rt%u %ux%u fmt=%u d3dfmt=%u draws=%u maxRGB=%u litPixels(sampled)=%u/%u%s", (unsigned long long)frame_no,
                 n, d.w, d.h, static_cast<unsigned>(d.fmt), d.d3dfmt, d.draws, maxc, lit, ow * oh,
                 d.presented ? " [PRESENTED]" : "");
            if (n < 7 && frame_no == 150) {
                double mx = 1e-9;
                for (int ay = 0; ay < 36; ++ay)
                    for (int ax = 0; ax < 64; ++ax)
                        if (artN[ay][ax]) mx = std::max(mx, art[ay][ax] / artN[ay][ax]);
                logf("art rt%u %ux%u fmt=%u max=%.3g (log scale, 4 decades)", n, d.w, d.h, d.fmt, mx);
                static const char ramp[] = " .:-=+*#%@";
                for (int ay = 0; ay < 36; ay += 2) {
                    char row[70];
                    for (int ax = 0; ax < 64; ++ax) {
                        const double v = artN[ay][ax] ? art[ay][ax] / artN[ay][ax] : 0.0;
                        int ci = 0;
                        if (v > 0) ci = static_cast<int>((std::log10(v / mx) + 4.0) / 4.0 * 9.99);
                        row[ax] = ramp[std::clamp(ci, 0, 9)];
                    }
                    row[64] = 0;
                    logf("art|%s", row);
                }
            }
            {
                char g[900];
                int o = std::snprintf(g, sizeof(g), "grid rt%u nonfinite=%u rows(RGBA mean, 8 cols):", n, nonfinite);
                for (int cy = 0; cy < 4 && o > 0 && o < 820; ++cy) {
                    o += std::snprintf(g + o, sizeof(g) - o, " |");
                    for (int cx = 0; cx < 8 && o > 0 && o < 820; ++cx) {
                        const double k = cellN[cy][cx] ? 1.0 / cellN[cy][cx] : 0.0;
                        o += std::snprintf(g + o, sizeof(g) - o, " %.2g,%.2g,%.2g,%.2g", cell[cy][cx][0] * k,
                                           cell[cy][cx][1] * k, cell[cy][cx][2] * k, cell[cy][cx][3] * k);
                    }
                }
                logf("%s", g);
            }
            retire_buffer(d.buf);
            ++n;
        }
        dumps.clear();
    }

    void abandon_frame() {
        end_rendering();
        vkEndCommandBuffer(fs->cb_up);
        vkEndCommandBuffer(fs->cb_main);
        frame_open = false;
    }

    void log_stats() {
        static uint64_t last_wall = 0;
        const uint64_t nw = now_ns();
        logf("PERF last60frames wall=%llums renderer: draw=%llums clear=%llums present=%llums (rest=game logic+waits)",
             (unsigned long long)(last_wall ? (nw - last_wall) / 1000000ull : 0), (unsigned long long)(g_ns_draw / 1000000ull),
             (unsigned long long)(g_ns_clear / 1000000ull), (unsigned long long)(g_ns_present / 1000000ull));
        const double draw_us = g_n_draws ? (static_cast<double>(g_ns_draw) / 1000.0 / static_cast<double>(g_n_draws)) : 0.0;
        logf("PERF2 gpuwait=%llums pipecreate=%llums (n=%llu) readback=%llums (n=%llu) draws=%llu draw_us=%.2f",
             (unsigned long long)(g_ns_gpuwait / 1000000ull), (unsigned long long)(g_ns_pipe / 1000000ull),
             (unsigned long long)g_n_pipe, (unsigned long long)(g_ns_readback / 1000000ull),
             (unsigned long long)g_n_readback, (unsigned long long)g_n_draws, draw_us);
        last_wall = nw; g_ns_draw = g_ns_clear = g_ns_present = 0;
        g_ns_gpuwait = g_ns_pipe = g_ns_readback = g_n_pipe = g_n_readback = g_n_draws = 0;
        timespec ts{};
        clock_gettime(CLOCK_MONOTONIC, &ts);
        logf("t=%llums frame=%llu draws=%llu clears=%llu pipes=%llu shaders=%llu texUp=%llu (%lluMB) bufUp=%llu dynRing=%llu rt=%llu "
             "skip{decl=%llu shader=%llu pipe=%llu ring=%llu vb=%llu rt=%llu topo=%llu} texDummy=%llu",
             (unsigned long long)(ts.tv_sec * 1000ull + ts.tv_nsec / 1000000ull),
             (unsigned long long)frame_no, (unsigned long long)g_stats.draws, (unsigned long long)g_stats.clears,
             (unsigned long long)g_stats.pipelines, (unsigned long long)g_stats.shaders,
             (unsigned long long)g_stats.tex_uploads, (unsigned long long)(g_stats.tex_bytes >> 20),
             (unsigned long long)g_stats.buf_uploads, (unsigned long long)g_stats.buf_dyn_ring, (unsigned long long)g_stats.rt_created,
             (unsigned long long)g_stats.skip_no_decl, (unsigned long long)g_stats.skip_shader,
             (unsigned long long)g_stats.skip_pipeline, (unsigned long long)g_stats.skip_ring,
             (unsigned long long)g_stats.skip_vb, (unsigned long long)g_stats.skip_rt,
             (unsigned long long)g_stats.skip_topology, (unsigned long long)g_stats.tex_dummy);
    }
};

Renderer& R() {
    static Renderer r;
    return r;
}

bool ensure_ready() {
    Renderer& r = R();
    if (r.ready) return true;
    if (r.disabled) return false;
    // Throttle init attempts while the swapchain does not exist yet.
    static uint32_t tries = 0;
    if ((tries++ & 0x3FF) != 0) return false;
    return r.init();
}

void draw_hook(const DrawRecord& rec, const uint8_t* uv, uint64_t uvb, const uint8_t* ui, uint64_t uib) {
    if (!ensure_ready()) return;
    ++g_n_draws;
    const uint64_t t0 = now_ns();
    R().on_draw(rec, uv, uvb, ui, uib);
    g_ns_draw += now_ns() - t0;
}
void clear_hook(const ClearRecord& rec) {
    if (!ensure_ready()) return;
    const uint64_t t0 = now_ns();
    R().on_clear(rec);
    g_ns_clear += now_ns() - t0;
}

}  // namespace

bool readback_hook(uint64_t va, void* dst, uint32_t dw, uint32_t dh, uint32_t pitch,
                   uint32_t fmt) noexcept {
    Renderer& r = R();
    if (!r.ready || r.disabled) return false;
    return r.readback(va, dst, dw, dh, pitch, fmt);
}

void install() noexcept {
    d3d9rec::recorder_set_hooks(&draw_hook, &clear_hook);
    d3d9res::set_readback_hook(&readback_hook);
}

bool present() noexcept {
    Renderer& r = R();
    if (!r.ready || r.disabled) return false;
    const uint64_t t0 = now_ns();
    const bool pr = r.do_present();
    g_ns_present += now_ns() - t0;
    return pr;
}

bool active() noexcept { return R().ready && !R().disabled; }

}  // namespace outlast::vkr
