// Host test for the real Direct3D9 resource layer (shims/d3d9_resources.cpp).
//
// Build and run:
//   clang++ -std=c++20 -U__ANDROID__ -Ishims -Iruntime -Wall -Wextra -Werror -pthread \
//     tools/d3d9_res_test/d3d9_res_test.cpp shims/d3d9_resources.cpp \
//     -o build/d3d9_res_test && ./build/d3d9_res_test
//
// Guest memory is faked the same way as tools/d3d9_state_test: a host buffer is
// installed as g_mem_base, so kBase + offset is a guest address. Objects come
// back as host pointers, and their vtable slots are called through the real
// dispatch table, so this also checks the vtable wiring.

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

#include "../../runtime/cpu_context.h"
#include "../../shims/d3d9_resources.h"

namespace {

using outlast::CPUContext;
namespace res = outlast::shims::d3d9res;

extern "C" void outlast_dump_d3d_res_calls() noexcept;

constexpr uint64_t kBase = outlast::OL_IMAGE_BASE;
constexpr uint32_t kS_OK = 0;
constexpr uint32_t kInvalidCall = 0x8876086Cu;

// Scratch areas inside the fake guest image.
constexpr uint64_t kOut = 0x1000;
constexpr uint64_t kRect = 0x1100;
constexpr uint64_t kPoint = 0x1140;
constexpr uint64_t kDesc = 0x1200;
constexpr uint64_t kLockedRect = 0x1300;
constexpr uint64_t kLockedBox = 0x1320;
constexpr uint64_t kCode = 0x2000;
constexpr uint64_t kDecl = 0x2200;
constexpr uint64_t kReadBack = 0x2400;
constexpr uint64_t kSize = 0x2500;
constexpr uint64_t kGuid = 0x2600;
constexpr uint64_t kData = 0x3000;
constexpr uint64_t kStack = 0x18000;
constexpr size_t kMemSize = 0x20000;

int g_pass = 0;
int g_fail = 0;

void check(bool ok, const char* what) {
    if (ok) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("  FAIL: %s\n", what);
    }
}

struct Guest {
    std::vector<uint8_t> mem;

    Guest() {
        mem.assign(kMemSize, 0);
        outlast::g_mem_base = mem.data();
        outlast::g_mem_span = mem.size();
    }
    template <typename T>
    void put(uint64_t off, T v) {
        std::memcpy(&mem[static_cast<size_t>(off)], &v, sizeof(T));
    }
    template <typename T>
    T get(uint64_t off) const {
        T v{};
        std::memcpy(&v, &mem[static_cast<size_t>(off)], sizeof(T));
        return v;
    }
    void bytes(uint64_t off, const void* src, size_t n) {
        std::memcpy(&mem[static_cast<size_t>(off)], src, n);
    }
    static uint64_t va(uint64_t off) { return kBase + off; }
};

Guest* g = nullptr;
constexpr uint64_t kDevice = 0x140100000ULL;

CPUContext make_ctx_at(uint64_t self, uint64_t stack_off) {
    CPUContext c{};
    c.rsp = Guest::va(stack_off);
    c.rcx = self;
    return c;
}

CPUContext make_ctx(uint64_t self) { return make_ctx_at(self, kStack); }

void set_stack_arg(CPUContext& c, uint32_t index, uint64_t value) {
    std::memcpy(outlast::mem_translate(c.rsp + 0x28 + 8ULL * index), &value, sizeof(value));
}

void set_rect(uint64_t off, int32_t l, int32_t t, int32_t r, int32_t b) {
    g->put<int32_t>(off + 0, l);
    g->put<int32_t>(off + 4, t);
    g->put<int32_t>(off + 8, r);
    g->put<int32_t>(off + 12, b);
}

// Calls vtable slot `slot` of `obj` through the real dispatch table.
uint32_t call_slot(uint64_t obj, uint32_t slot, CPUContext& c) {
    c.rcx = obj;
    auto* vtbl = *reinterpret_cast<uint64_t* const*>(outlast::mem_translate(obj));
    if (vtbl == nullptr || !outlast::g_func_table.dispatch(vtbl[slot], &c)) {
        return 0xDEADDEADu;
    }
    return static_cast<uint32_t>(c.rax);
}

uint32_t call_dev(void (*fn)(CPUContext*), CPUContext& c) {
    fn(&c);
    return static_cast<uint32_t>(c.rax);
}

// ---- creation helpers -----------------------------------------------------

uint64_t create_texture(uint32_t w, uint32_t h, uint32_t levels, uint32_t format,
                        uint32_t usage = 0) {
    CPUContext c = make_ctx(kDevice);
    c.rdx = w;
    c.r8 = h;
    c.r9 = levels;
    set_stack_arg(c, 0, usage);
    set_stack_arg(c, 1, format);
    set_stack_arg(c, 2, 0);
    set_stack_arg(c, 3, Guest::va(kOut));
    g->put<uint64_t>(kOut, 0);
    check(call_dev(&res::create_texture, c) == kS_OK, "CreateTexture returns S_OK");
    return g->get<uint64_t>(kOut);
}

uint64_t create_cube(uint32_t edge, uint32_t levels, uint32_t format) {
    CPUContext c = make_ctx(kDevice);
    c.rdx = edge;
    c.r8 = levels;
    c.r9 = 0;
    set_stack_arg(c, 0, format);
    set_stack_arg(c, 1, 0);
    set_stack_arg(c, 2, Guest::va(kOut));
    g->put<uint64_t>(kOut, 0);
    check(call_dev(&res::create_cube_texture, c) == kS_OK, "CreateCubeTexture returns S_OK");
    return g->get<uint64_t>(kOut);
}

uint64_t create_volume(uint32_t w, uint32_t h, uint32_t d, uint32_t levels, uint32_t format) {
    CPUContext c = make_ctx(kDevice);
    c.rdx = w;
    c.r8 = h;
    c.r9 = d;
    set_stack_arg(c, 0, levels);
    set_stack_arg(c, 1, 0);
    set_stack_arg(c, 2, format);
    set_stack_arg(c, 3, 0);
    set_stack_arg(c, 4, Guest::va(kOut));
    g->put<uint64_t>(kOut, 0);
    check(call_dev(&res::create_volume_texture, c) == kS_OK, "CreateVolumeTexture returns S_OK");
    return g->get<uint64_t>(kOut);
}

enum class Buf { Vertex, Index };

uint64_t create_buffer(Buf which, uint32_t length, uint32_t fmt_or_fvf) {
    CPUContext c = make_ctx(kDevice);
    c.rdx = length;
    c.r8 = 0;  // usage
    c.r9 = fmt_or_fvf;
    set_stack_arg(c, 0, 0);  // pool
    set_stack_arg(c, 1, Guest::va(kOut));
    g->put<uint64_t>(kOut, 0);
    const uint32_t hr = call_dev((which == Buf::Vertex) ? &res::create_vertex_buffer
                                                        : &res::create_index_buffer,
                                 c);
    check(hr == kS_OK, "CreateBuffer returns S_OK");
    return g->get<uint64_t>(kOut);
}

uint64_t create_surface(uint32_t w, uint32_t h, uint32_t format) {
    CPUContext c = make_ctx(kDevice);
    c.rdx = w;
    c.r8 = h;
    c.r9 = format;
    set_stack_arg(c, 0, 0);  // pool
    set_stack_arg(c, 1, Guest::va(kOut));
    g->put<uint64_t>(kOut, 0);
    check(call_dev(&res::create_offscreen_plain_surface, c) == kS_OK,
          "CreateOffscreenPlainSurface returns S_OK");
    return g->get<uint64_t>(kOut);
}

uint64_t create_rt(uint32_t w, uint32_t h, uint32_t format) {
    CPUContext c = make_ctx(kDevice);
    c.rdx = w;
    c.r8 = h;
    c.r9 = format;
    set_stack_arg(c, 0, 0);
    set_stack_arg(c, 1, 0);
    set_stack_arg(c, 2, 0);
    set_stack_arg(c, 3, Guest::va(kOut));
    g->put<uint64_t>(kOut, 0);
    check(call_dev(&res::create_render_target, c) == kS_OK, "CreateRenderTarget returns S_OK");
    return g->get<uint64_t>(kOut);
}

// ---- method helpers -------------------------------------------------------

uint32_t release_obj(uint64_t obj) {
    CPUContext c = make_ctx(obj);
    return call_slot(obj, 2, c);
}

uint32_t addref_obj(uint64_t obj) {
    CPUContext c = make_ctx(obj);
    return call_slot(obj, 1, c);
}

struct Locked {
    uint32_t hr = 0;
    int32_t pitch = 0;
    uint8_t* bits = nullptr;
};

// LockRect for a texture (face 0) or a surface.
Locked lock_rect(uint64_t obj, uint32_t slot, uint32_t level, bool use_rect, int32_t l, int32_t t,
                 int32_t r, int32_t b) {
    CPUContext c = make_ctx(obj);
    Locked out;
    g->put<uint64_t>(kLockedRect + 8, 0);
    if (slot == 19) {  // texture LockRect(Level, D3DLOCKED_RECT*, RECT*, Flags)
        c.rdx = level;
        c.r8 = Guest::va(kLockedRect);
        c.r9 = use_rect ? Guest::va(kRect) : 0;
        if (use_rect) {
            set_rect(kRect, l, t, r, b);
        }
    } else {  // surface LockRect(D3DLOCKED_RECT*, RECT*, Flags)
        c.rdx = Guest::va(kLockedRect);
        c.r8 = use_rect ? Guest::va(kRect) : 0;
        c.r9 = 0;
        if (use_rect) {
            set_rect(kRect, l, t, r, b);
        }
    }
    out.hr = call_slot(obj, slot, c);
    out.pitch = g->get<int32_t>(kLockedRect + 0);
    out.bits = reinterpret_cast<uint8_t*>(g->get<uint64_t>(kLockedRect + 8));
    return out;
}

uint32_t unlock_rect(uint64_t obj, uint32_t slot, uint32_t level) {
    CPUContext c = make_ctx(obj);
    c.rdx = level;
    return call_slot(obj, slot, c);
}

struct BufLock {
    uint32_t hr = 0;
    uint8_t* ptr = nullptr;
};

BufLock buf_lock(uint64_t obj, uint64_t offset, uint64_t size) {
    CPUContext c = make_ctx(obj);
    BufLock out;
    g->put<uint64_t>(kOut, 0);
    c.rdx = offset;
    c.r8 = size;
    c.r9 = Guest::va(kOut);
    out.hr = call_slot(obj, 11, c);
    out.ptr = reinterpret_cast<uint8_t*>(g->get<uint64_t>(kOut));
    return out;
}

uint32_t buf_unlock(uint64_t obj) {
    CPUContext c = make_ctx(obj);
    return call_slot(obj, 12, c);
}

uint32_t get_desc(uint64_t obj, uint32_t slot) {
    CPUContext c = make_ctx(obj);
    c.rdx = Guest::va(kDesc);
    std::memset(&g->mem[static_cast<size_t>(kDesc)], 0, 64);
    return call_slot(obj, slot, c);
}

// GetLevelDesc(Level, pDesc) has the level in rdx and the out pointer in r8.
uint32_t get_level_desc(uint64_t obj, uint32_t level) {
    CPUContext c = make_ctx(obj);
    c.rdx = level;
    c.r8 = Guest::va(kDesc);
    std::memset(&g->mem[static_cast<size_t>(kDesc)], 0, 64);
    return call_slot(obj, 17, c);
}

void fill_surface(uint64_t surf, uint32_t color, bool use_rect, int32_t l, int32_t t, int32_t r,
                  int32_t b) {
    CPUContext c = make_ctx(surf);
    c.rdx = surf;
    c.r8 = use_rect ? Guest::va(kRect) : 0;
    c.r9 = color;
    if (use_rect) {
        set_rect(kRect, l, t, r, b);
    }
    check(call_dev(&res::color_fill, c) == kS_OK, "ColorFill returns S_OK");
}

uint32_t pixel(uint64_t obj, uint32_t level, uint32_t x, uint32_t y) {
    res::ResourceView v{};
    check(res::lookup(obj, &v), "lookup for pixel read");
    const uint8_t* base = res::level_data(obj, 0, level);
    const uint32_t pitch = res::level_pitch(obj, 0, level);
    uint32_t value = 0;
    std::memcpy(&value, base + static_cast<uint64_t>(y) * pitch + static_cast<uint64_t>(x) * 4, 4);
    return value;
}

// ---- tests ----------------------------------------------------------------

void test_format_table() {
    check(res::format_info(21).bytes_per_block == 4, "A8R8G8B8 is 4 bytes");
    check(res::format_info(50).bytes_per_block == 1, "L8 is 1 byte");
    check(res::format_info(80).bytes_per_block == 2, "D16 is 2 bytes");
    check(res::format_info(36).bytes_per_block == 8, "A16B16G16R16 is 8 bytes");
    check(res::format_info(116).bytes_per_block == 16, "A32B32G32R32F is 16 bytes");
    check(res::format_info(0x31545844u).bytes_per_block == 8, "DXT1 block is 8 bytes");
    check(res::format_info(0x35545844u).bytes_per_block == 16, "DXT5 block is 16 bytes");
    check(res::format_info(0x4C4C554Eu).bytes_per_block == 0, "'NULL' format has no storage");
}

void test_texture_layout() {
    const uint64_t dxt = create_texture(256, 256, 1, 0x31545844u);
    res::ResourceView v{};
    check(res::lookup(dxt, &v), "texture lookup");
    check(v.kind == res::Kind::Texture, "kind is Texture");
    check(v.width == 256 && v.height == 256 && v.levels == 1, "256x256 one level");
    check(res::level_pitch(dxt, 0, 0) == 512, "DXT1 256 wide pitch is 512");
    check(res::level_size(dxt, 0, 0) == 32768, "DXT1 256x256 level 0 is 32768 bytes");
    check(v.data != nullptr, "texels have a host buffer");

    const uint64_t full = create_texture(256, 256, 0, 0x31545844u);
    check(res::lookup(full, &v) && v.levels == 9, "levels=0 gives the full 9-level chain");
    check(res::level_size(full, 0, 8) == 8, "1x1 DXT1 level is 8 bytes");
    check(res::level_pitch(full, 0, 8) == 8, "1x1 DXT1 pitch is 8");
    check(res::level_size(full, 0, 0) == 32768, "level 0 of the chain is still 32768");

    const uint64_t argb = create_texture(256, 256, 1, 21);
    check(res::level_pitch(argb, 0, 0) == 1024, "A8R8G8B8 256 pitch is 1024");
    check(res::level_size(argb, 0, 0) == 262144, "A8R8G8B8 256x256 is 262144 bytes");

    check(get_level_desc(argb, 0) == kS_OK, "GetLevelDesc returns S_OK");
    check(g->get<uint32_t>(kDesc + 0) == 21, "level desc format");
    check(g->get<uint32_t>(kDesc + 4) == 3, "level desc type is TEXTURE");
    check(g->get<uint32_t>(kDesc + 24) == 256 && g->get<uint32_t>(kDesc + 28) == 256,
          "level desc width/height");

    CPUContext c = make_ctx(argb);
    check(call_slot(argb, 10, c) == 3, "GetType returns D3DRTYPE_TEXTURE");

    const uint64_t mip = create_texture(64, 64, 0, 21);
    check(res::lookup(mip, &v) && v.levels == 7, "64x64 full chain has 7 levels");
    check(res::level_pitch(mip, 0, 6) == 4 && res::level_size(mip, 0, 6) == 4,
          "1x1 A8R8G8B8 level is 4 bytes");
}

void test_lock_unlock() {
    const uint64_t tex = create_texture(64, 64, 0, 21);
    const res::ResourceView before{};
    (void)before;

    Locked l0 = lock_rect(tex, 19, 0, false, 0, 0, 0, 0);
    check(l0.hr == kS_OK, "LockRect without a rect returns S_OK");
    check(l0.pitch == 256, "pitch is 64 * 4");
    res::ResourceView v{};
    res::lookup(tex, &v);
    check(l0.bits == v.data, "pBits is the start of the level");

    // Write through the pointer and read it back through a second lock.
    std::memset(l0.bits, 0x5A, 256);
    check(unlock_rect(tex, 20, 0) == kS_OK, "UnlockRect returns S_OK");
    Locked l1 = lock_rect(tex, 19, 0, false, 0, 0, 0, 0);
    check(l1.bits != nullptr && l1.bits[0] == 0x5A && l1.bits[255] == 0x5A,
          "data written through Lock is still there");
    check(unlock_rect(tex, 20, 0) == kS_OK, "second UnlockRect");

    Locked rl = lock_rect(tex, 19, 1, true, 8, 8, 24, 24);
    check(rl.hr == kS_OK, "LockRect with a rect returns S_OK");
    check(rl.pitch == 128, "level 1 pitch is 32 * 4");
    res::ResourceView v1{};
    res::lookup(tex, &v1);
    check(rl.bits == res::level_data(tex, 0, 1) + 8 * 128 + 8 * 4,
          "pBits points at (8,8) inside level 1");
    check(unlock_rect(tex, 20, 1) == kS_OK, "UnlockRect level 1");

    const uint32_t d0 = res::dirty_generation(tex);
    Locked bad = lock_rect(tex, 19, 0, true, 0, 0, 100, 64);
    check(bad.hr == kInvalidCall, "rect past the width returns INVALIDCALL");
    Locked bad2 = lock_rect(tex, 19, 9, false, 0, 0, 0, 0);
    check(bad2.hr == kInvalidCall, "lock on a missing level returns INVALIDCALL");
    check(res::dirty_generation(tex) >= d0, "dirty generation did not go backwards");

    const uint64_t cube = create_cube(16, 0, 0x31545844u);
    res::ResourceView cv{};
    check(res::lookup(cube, &cv) && cv.levels == 5 && cv.faces == 6, "cube has 6 faces, 5 levels");
    check(get_level_desc(cube, 0) == kS_OK && g->get<uint32_t>(kDesc + 4) == 5,
          "cube level desc type is CUBETEXTURE");
    check(res::level_size(cube, 1, 0) == 128, "cube face 1 level 0 is 128 bytes");

    CPUContext cc = make_ctx(cube);
    cc.rdx = 2;  // face
    cc.r8 = 1;   // level
    cc.r9 = Guest::va(kLockedRect);
    set_stack_arg(cc, 0, 0);
    g->put<uint64_t>(kLockedRect + 8, 0);
    check(call_slot(cube, 19, cc) == kS_OK, "cube LockRect returns S_OK");
    check(g->get<uint64_t>(kLockedRect + 8) ==
              reinterpret_cast<uint64_t>(res::level_data(cube, 2, 1)),
          "cube LockRect points at the requested face and level");
}

void test_volume() {
    const uint64_t vol = create_volume(8, 8, 8, 1, 21);
    res::ResourceView v{};
    check(res::lookup(vol, &v), "volume texture lookup");
    check(v.kind == res::Kind::VolumeTexture, "kind is VolumeTexture");
    check(res::level_size(vol, 0, 0) == 2048, "8x8x8 A8R8G8B8 level is 2048 bytes");
    check(get_level_desc(vol, 0) == kS_OK, "volume GetLevelDesc");
    check(g->get<uint32_t>(kDesc + 4) == 4, "volume level desc type is VOLUMETEXTURE");
    check(g->get<uint32_t>(kDesc + 16) == 8 && g->get<uint32_t>(kDesc + 20) == 8 &&
              g->get<uint32_t>(kDesc + 24) == 8,
          "volume level desc width/height/depth");

    CPUContext c = make_ctx(vol);
    c.rdx = 0;
    c.r8 = Guest::va(kOut);
    g->put<uint64_t>(kOut, 0);
    check(call_slot(vol, 18, c) == kS_OK, "GetVolumeLevel returns S_OK");
    const uint64_t level = g->get<uint64_t>(kOut);
    check(level != 0, "volume level pointer is not null");

    CPUContext dc = make_ctx(level);
    dc.rdx = Guest::va(kDesc);
    std::memset(&g->mem[(size_t)kDesc], 0, 32);
    check(call_slot(level, 8, dc) == kS_OK, "volume level GetDesc");
    check(g->get<uint32_t>(kDesc + 4) == 2 && g->get<uint32_t>(kDesc + 24) == 8,
          "volume desc type 2 and depth 8");

    CPUContext lc = make_ctx(level);
    lc.rdx = Guest::va(kLockedBox);
    lc.r8 = 0;  // whole volume
    g->put<uint64_t>(kLockedBox + 8, 0);
    check(call_slot(level, 9, lc) == kS_OK, "volume LockBox returns S_OK");
    check(g->get<int32_t>(kLockedBox + 0) == 32, "volume row pitch is 32");
    check(g->get<int32_t>(kLockedBox + 4) == 256, "volume slice pitch is 256");
    check(g->get<uint64_t>(kLockedBox + 8) == reinterpret_cast<uint64_t>(res::level_data(vol, 0, 0)),
          "LockBox points at the volume data");
}

void test_buffers() {
    const uint64_t vb = create_buffer(Buf::Vertex, 1024, 0x112);
    res::ResourceView v{};
    check(res::lookup(vb, &v) && v.kind == res::Kind::VertexBuffer, "vertex buffer lookup");
    check(v.size_bytes == 1024 && v.fvf == 0x112, "vertex buffer size and FVF");
    check(get_desc(vb, 13) == kS_OK, "vertex buffer GetDesc");
    check(g->get<uint32_t>(kDesc + 4) == 6, "vertex buffer desc type 6");
    check(g->get<uint32_t>(kDesc + 16) == 1024, "vertex buffer desc size");
    check(g->get<uint32_t>(kDesc + 20) == 0x112, "vertex buffer desc FVF");

    BufLock whole = buf_lock(vb, 0, 0);
    check(whole.hr == kS_OK, "Lock whole buffer");
    check(whole.ptr == v.data, "whole buffer lock points at the base");
    check(buf_unlock(vb) == kS_OK, "Unlock buffer");

    BufLock part = buf_lock(vb, 256, 256);
    check(part.hr == kS_OK, "partial buffer lock");
    check(part.ptr == v.data + 256, "partial lock points at the offset");
    std::memset(part.ptr, 0x77, 256);
    check(buf_unlock(vb) == kS_OK, "partial unlock");
    BufLock read = buf_lock(vb, 256, 4);
    check(read.hr == kS_OK && read.ptr[0] == 0x77, "written vertex data is visible");
    check(buf_unlock(vb) == kS_OK, "read unlock");

    check(buf_lock(vb, 1024, 0).hr == kInvalidCall, "lock at the end returns INVALIDCALL");
    check(buf_lock(vb, 768, 512).hr == kInvalidCall, "lock past the end returns INVALIDCALL");
    check(buf_lock(vb, 2048, 4).hr == kInvalidCall, "lock far past the end returns INVALIDCALL");

    const uint64_t ib = create_buffer(Buf::Index, 512, 101);
    check(res::lookup(ib, &v) && v.kind == res::Kind::IndexBuffer && v.format == 101,
          "index buffer lookup");
    check(get_desc(ib, 13) == kS_OK && g->get<uint32_t>(kDesc + 4) == 7,
          "index buffer desc type 7");
    check(g->get<uint32_t>(kDesc + 16) == 512, "index buffer desc size");
}

void test_copies() {
    const uint64_t src = create_surface(8, 8, 21);
    const uint64_t dst = create_surface(8, 8, 21);
    fill_surface(src, 0x11223344, false, 0, 0, 0, 0);
    fill_surface(dst, 0x55667788, false, 0, 0, 0, 0);
    check(pixel(src, 0, 3, 3) == 0x11223344, "ColorFill wrote the source");
    check(pixel(dst, 0, 0, 0) == 0x55667788, "ColorFill wrote the destination");

    CPUContext c = make_ctx(kDevice);
    c.rdx = src;
    c.r8 = 0;
    c.r9 = dst;
    set_stack_arg(c, 0, 0);
    check(call_dev(&res::update_surface, c) == kS_OK, "UpdateSurface returns S_OK");
    check(pixel(dst, 0, 0, 0) == 0x11223344 && pixel(dst, 0, 7, 7) == 0x11223344,
          "UpdateSurface copied every pixel");

    // Rect copy into a corner.
    const uint64_t dst2 = create_surface(8, 8, 21);
    fill_surface(dst2, 0x00000000, false, 0, 0, 0, 0);
    set_rect(kRect, 0, 0, 2, 2);
    g->put<int32_t>(kPoint + 0, 4);
    g->put<int32_t>(kPoint + 4, 4);
    CPUContext c2 = make_ctx(kDevice);
    c2.rdx = src;
    c2.r8 = Guest::va(kRect);
    c2.r9 = dst2;
    set_stack_arg(c2, 0, Guest::va(kPoint));
    check(call_dev(&res::update_surface, c2) == kS_OK, "UpdateSurface with a rect");
    check(pixel(dst2, 0, 4, 4) == 0x11223344 && pixel(dst2, 0, 5, 5) == 0x11223344,
          "rect landed at the destination point");
    check(pixel(dst2, 0, 0, 0) == 0 && pixel(dst2, 0, 6, 6) == 0,
          "pixels outside the rect are unchanged");

    // StretchRect with the same size and format.
    const uint64_t srcd = create_surface(4, 4, 21);
    const uint64_t dstd = create_surface(4, 4, 21);
    fill_surface(srcd, 0xAABBCCDD, false, 0, 0, 0, 0);
    fill_surface(dstd, 0, false, 0, 0, 0, 0);
    CPUContext s1 = make_ctx(kDevice);
    s1.rdx = srcd;
    s1.r8 = 0;
    s1.r9 = dstd;
    set_stack_arg(s1, 0, 0);
    set_stack_arg(s1, 1, 0);
    check(call_dev(&res::stretch_rect, s1) == kS_OK, "StretchRect returns S_OK");
    check(pixel(dstd, 0, 3, 3) == 0xAABBCCDD, "same-size StretchRect copied pixels");

    // Nearest-neighbour scale 2x2 -> 4x4.
    const uint64_t small = create_surface(2, 2, 21);
    {
        res::ResourceView v{};
        res::lookup(small, &v);
        const uint32_t colors[4] = {0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u};
        for (uint32_t i = 0; i < 4; ++i) {
            const uint64_t off = static_cast<uint64_t>(i / 2) * 8 + (i % 2) * 4;
            std::memcpy(const_cast<uint8_t*>(v.data) + off, &colors[i], 4);
        }
    }
    const uint64_t big = create_surface(4, 4, 21);
    fill_surface(big, 0, false, 0, 0, 0, 0);
    CPUContext s2 = make_ctx(kDevice);
    s2.rdx = small;
    s2.r8 = 0;
    s2.r9 = big;
    set_stack_arg(s2, 0, 0);
    set_stack_arg(s2, 1, 0);
    check(call_dev(&res::stretch_rect, s2) == kS_OK, "scaled StretchRect returns S_OK");
    check(pixel(big, 0, 0, 0) == 0x11111111, "scaled top-left pixel");
    check(pixel(big, 0, 3, 0) == 0x22222222, "scaled top-right pixel");
    check(pixel(big, 0, 0, 3) == 0x33333333, "scaled bottom-left pixel");
    check(pixel(big, 0, 3, 3) == 0x44444444, "scaled bottom-right pixel");

    // ColorFill on a rect only changes that rect.
    const uint64_t fill = create_surface(8, 8, 21);
    fill_surface(fill, 0, false, 0, 0, 0, 0);
    fill_surface(fill, 0x00FF00FF, true, 2, 2, 6, 6);
    check(pixel(fill, 0, 2, 2) == 0x00FF00FF && pixel(fill, 0, 5, 5) == 0x00FF00FF,
          "ColorFill filled the rect");
    check(pixel(fill, 0, 1, 1) == 0 && pixel(fill, 0, 6, 6) == 0,
          "ColorFill left the outside alone");

    // UpdateTexture copies mip 0 of a whole texture chain.
    const uint64_t texA = create_texture(4, 4, 1, 21);
    const uint64_t texB = create_texture(4, 4, 1, 21);
    {
        res::ResourceView v{};
        res::lookup(texA, &v);
        std::memset(const_cast<uint8_t*>(v.data), 0x99, static_cast<size_t>(v.size_bytes));
    }
    CPUContext ut = make_ctx(kDevice);
    ut.rdx = texA;
    ut.r8 = texB;
    check(call_dev(&res::update_texture, ut) == kS_OK, "UpdateTexture returns S_OK");
    check(res::level_data(texB, 0, 0)[0] == 0x99 && res::level_data(texB, 0, 0)[63] == 0x99,
          "UpdateTexture copied the level");
}

void test_surface_aliasing() {
    const uint64_t tex = create_texture(32, 32, 0, 21);
    CPUContext c = make_ctx(tex);
    c.rdx = 0;
    c.r8 = Guest::va(kOut);
    g->put<uint64_t>(kOut, 0);
    check(call_slot(tex, 18, c) == kS_OK, "GetSurfaceLevel returns S_OK");
    const uint64_t surf = g->get<uint64_t>(kOut);
    check(surf != 0, "surface pointer is not null");

    res::ResourceView sv{};
    check(res::lookup(surf, &sv) && sv.kind == res::Kind::Surface, "surface lookup");
    check(sv.container == tex, "surface container is the texture");

    CPUContext gcc = make_ctx(surf);
    gcc.rdx = 0;
    gcc.r8 = Guest::va(kOut);
    g->put<uint64_t>(kOut, 0);
    check(call_slot(surf, 11, gcc) == kS_OK, "GetContainer returns S_OK");
    check(g->get<uint64_t>(kOut) == tex, "GetContainer returns the owning texture");

    Locked sl = lock_rect(surf, 13, 0, true, 2, 3, 6, 7);
    check(sl.hr == kS_OK, "surface LockRect returns S_OK");
    const uint32_t marker = 0xCAFEBABEu;
    std::memcpy(sl.bits, &marker, 4);
    check(unlock_rect(surf, 14, 0) == kS_OK, "surface UnlockRect");

    Locked tl = lock_rect(tex, 19, 0, false, 0, 0, 0, 0);
    check(tl.hr == kS_OK, "texture lock after surface write");
    uint32_t read = 0;
    std::memcpy(&read, tl.bits + 3 * 128 + 2 * 4, 4);
    check(read == marker, "surface and texture share the same memory");
    check(unlock_rect(tex, 20, 0) == kS_OK, "texture unlock");

    // GetContainer took a reference; drop it again.
    check(release_obj(tex) == 2, "GetContainer reference drops back to 2");

    // The texture must survive a Release while the surface is alive.
    const uint32_t after = release_obj(tex);
    check(after == 1, "texture refcount is 1 after Release (surface holds one)");
    res::ResourceView still{};
    check(res::lookup(tex, &still), "texture object is still alive");
    Locked again = lock_rect(surf, 13, 0, false, 0, 0, 0, 0);
    check(again.hr == kS_OK && again.bits != nullptr, "surface still works after texture Release");
    check(unlock_rect(surf, 14, 0) == kS_OK, "surface unlock after texture Release");

    check(release_obj(surf) == 0, "releasing the surface drops the texture");
    res::ResourceView gone{};
    check(!res::lookup(tex, &gone), "texture is destroyed with its last surface");
    check(!res::lookup(surf, &gone), "surface is destroyed");

    // Refcount sequence on a plain texture.
    const uint64_t t2 = create_texture(4, 4, 1, 21);
    check(addref_obj(t2) == 2, "AddRef goes 1 -> 2");
    check(addref_obj(t2) == 3, "AddRef goes 2 -> 3");
    check(release_obj(t2) == 2, "Release goes 3 -> 2");
    check(release_obj(t2) == 1, "Release goes 2 -> 1");
    check(release_obj(t2) == 0, "Release goes 1 -> 0");
}

void test_shaders() {
    // vs_3_0 followed by the end token.
    const uint32_t code[2] = {0xFFFE0300u, 0x0000FFFFu};
    g->bytes(kCode, code, sizeof(code));
    CPUContext c = make_ctx(kDevice);
    c.rdx = Guest::va(kCode);
    c.r8 = Guest::va(kOut);
    g->put<uint64_t>(kOut, 0);
    check(call_dev(&res::create_vertex_shader, c) == kS_OK, "CreateVertexShader returns S_OK");
    const uint64_t vs = g->get<uint64_t>(kOut);
    res::ResourceView v{};
    check(res::lookup(vs, &v) && v.kind == res::Kind::VertexShader, "shader lookup");
    check(v.code_size == 8, "shader bytecode is copied (8 bytes)");
    check(v.shader_version == 0xFFFE0300u, "shader version token is kept");

    CPUContext g1 = make_ctx(vs);
    g1.rdx = 0;
    g1.r8 = Guest::va(kSize);
    g->put<uint32_t>(kSize, 0);
    check(call_slot(vs, 4, g1) == kS_OK, "GetFunction(size only) returns S_OK");
    check(g->get<uint32_t>(kSize) == 8, "GetFunction size query returns 8");
    CPUContext g2 = make_ctx(vs);
    g2.rdx = Guest::va(kReadBack);
    g2.r8 = Guest::va(kSize);
    g->put<uint32_t>(kSize, 8);
    std::memset(&g->mem[(size_t)kReadBack], 0, 8);
    check(call_slot(vs, 4, g2) == kS_OK, "GetFunction(copy) returns S_OK");
    check(std::memcmp(&g->mem[(size_t)kReadBack], code, 8) == 0, "GetFunction copied the bytes");

    // Same bytes give the same hash, different bytes a different hash.
    CPUContext c2 = make_ctx(kDevice);
    c2.rdx = Guest::va(kCode);
    c2.r8 = Guest::va(kOut);
    g->put<uint64_t>(kOut, 0);
    call_dev(&res::create_vertex_shader, c2);
    res::ResourceView v2{};
    res::lookup(g->get<uint64_t>(kOut), &v2);
    check(v2.code_hash == v.code_hash, "equal bytecode gives an equal hash");

    const uint32_t code2[3] = {0xFFFF0300u, 0x02000001u, 0x0000FFFFu};
    g->bytes(kCode, code2, sizeof(code2));
    CPUContext c3 = make_ctx(kDevice);
    c3.rdx = Guest::va(kCode);
    c3.r8 = Guest::va(kOut);
    g->put<uint64_t>(kOut, 0);
    check(call_dev(&res::create_pixel_shader, c3) == kS_OK, "CreatePixelShader returns S_OK");
    res::ResourceView v3{};
    res::lookup(g->get<uint64_t>(kOut), &v3);
    check(v3.shader_version == 0xFFFF0300u, "pixel shader version token");
    check(v3.code_hash != v.code_hash, "different bytecode gives a different hash");
    check(v3.code_size == 12, "pixel shader bytecode is 12 bytes");
}

void test_declaration() {
    const uint8_t elements[24] = {
        0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00,  // Stream 0, Offset 0, FLOAT3, POSITION
        0x00, 0x0C, 0x05, 0x00, 0x0A, 0x00, 0x00, 0x00,  // Stream 0, Offset 12, UBYTE4, COLOR
        0xFF, 0x00, 0x11, 0x00, 0x00, 0x00, 0x00, 0x00,  // end marker
    };
    g->bytes(kDecl, elements, sizeof(elements));
    CPUContext c = make_ctx(kDevice);
    c.rdx = Guest::va(kDecl);
    c.r8 = Guest::va(kOut);
    g->put<uint64_t>(kOut, 0);
    check(call_dev(&res::create_vertex_declaration, c) == kS_OK, "CreateVertexDeclaration S_OK");
    const uint64_t decl = g->get<uint64_t>(kOut);
    res::ResourceView v{};
    check(res::lookup(decl, &v) && v.kind == res::Kind::VertexDeclaration, "declaration lookup");
    check(v.element_count == 3, "three declaration elements incl. the end marker");

    CPUContext g1 = make_ctx(decl);
    g1.rdx = 0;
    g1.r8 = Guest::va(kSize);
    g->put<uint32_t>(kSize, 0);
    check(call_slot(decl, 4, g1) == kS_OK, "GetDeclaration(size only)");
    check(g->get<uint32_t>(kSize) == 3, "GetDeclaration count is 3");

    CPUContext g2 = make_ctx(decl);
    g2.rdx = Guest::va(kReadBack);
    g2.r8 = Guest::va(kSize);
    g->put<uint32_t>(kSize, 3);
    std::memset(&g->mem[(size_t)kReadBack], 0xEE, 24);
    check(call_slot(decl, 4, g2) == kS_OK, "GetDeclaration(copy)");
    check(std::memcmp(&g->mem[(size_t)kReadBack], elements, 24) == 0,
          "GetDeclaration copied the elements");
}

void test_private_data_and_targets() {
    const uint64_t tex = create_texture(4, 4, 1, 21);
    const uint32_t guid[4] = {0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u};
    g->bytes(kGuid, guid, sizeof(guid));
    const uint32_t payload = 0xDEADBEEFu;
    g->put<uint32_t>(kData, payload);

    CPUContext s = make_ctx(tex);
    s.rdx = Guest::va(kGuid);
    s.r8 = Guest::va(kData);
    s.r9 = 4;
    set_stack_arg(s, 0, 0);
    check(call_slot(tex, 4, s) == kS_OK, "SetPrivateData returns S_OK");

    CPUContext g1 = make_ctx(tex);
    g1.rdx = Guest::va(kGuid);
    g1.r8 = 0;
    g1.r9 = Guest::va(kSize);
    g->put<uint32_t>(kSize, 0);
    check(call_slot(tex, 5, g1) == kS_OK, "GetPrivateData(size only)");
    check(g->get<uint32_t>(kSize) == 4, "private data size is 4");

    CPUContext g2 = make_ctx(tex);
    g2.rdx = Guest::va(kGuid);
    g2.r8 = Guest::va(kReadBack);
    g2.r9 = Guest::va(kSize);
    g->put<uint32_t>(kSize, 4);
    check(call_slot(tex, 5, g2) == kS_OK, "GetPrivateData(copy)");
    check(g->get<uint32_t>(kReadBack) == payload, "private data came back unchanged");

    CPUContext f = make_ctx(tex);
    f.rdx = Guest::va(kGuid);
    check(call_slot(tex, 6, f) == kS_OK, "FreePrivateData returns S_OK");
    CPUContext g3 = make_ctx(tex);
    g3.rdx = Guest::va(kGuid);
    g3.r8 = 0;
    g3.r9 = Guest::va(kSize);
    check(call_slot(tex, 5, g3) == 0x8876086Au, "freed private data is NOTFOUND");

    const uint64_t rt = create_rt(64, 64, 21);
    CPUContext set = make_ctx(kDevice);
    set.rdx = 0;  // index
    set.r8 = rt;
    check(call_dev(&res::set_render_target, set) == kS_OK, "SetRenderTarget returns S_OK");
    CPUContext get = make_ctx(kDevice);
    get.rdx = 0;
    get.r8 = Guest::va(kOut);
    g->put<uint64_t>(kOut, 0);
    check(call_dev(&res::get_render_target, get) == kS_OK, "GetRenderTarget returns S_OK");
    check(g->get<uint64_t>(kOut) == rt, "GetRenderTarget returns the stored pointer");

    CPUContext gp = make_ctx(kDevice);
    gp.rdx = 0;
    gp.r8 = Guest::va(kOut);
    g->put<uint64_t>(kOut, 0);
    check(call_dev(&res::get_render_target, gp) == kS_OK, "default render target");
    check(g->get<uint64_t>(kOut) != 0, "default render target is not null");
}

int g_thread_ok = 0;

void thread_worker(uint64_t buf, uint64_t stack_off, uint64_t out_off, uint8_t fill,
                   uint32_t rounds) {
    for (uint32_t i = 0; i < rounds; ++i) {
        CPUContext c = make_ctx_at(buf, stack_off);
        g->put<uint64_t>(out_off, 0);
        c.rdx = 0;
        c.r8 = 1024;
        c.r9 = Guest::va(out_off);
        if (static_cast<uint32_t>(call_slot(buf, 11, c)) != kS_OK) {
            continue;
        }
        uint8_t* p = reinterpret_cast<uint8_t*>(g->get<uint64_t>(out_off));
        std::memset(p, static_cast<int>(fill), 1024);
        CPUContext u = make_ctx_at(buf, stack_off);
        if (static_cast<uint32_t>(call_slot(buf, 12, u)) == kS_OK) {
            __atomic_fetch_add(&g_thread_ok, 1, __ATOMIC_RELAXED);
        }
    }
}

void test_threads() {
    const uint64_t a = create_buffer(Buf::Vertex, 4096, 0);
    const uint64_t b = create_buffer(Buf::Vertex, 4096, 0);
    std::thread t1(thread_worker, a, kStack, kOut, 0x11, 200);
    std::thread t2(thread_worker, b, kStack + 0x100, kOut + 0x40, 0x22, 200);
    t1.join();
    t2.join();
    check(g_thread_ok == 400, "two threads locked different buffers 400 times");
    res::ResourceView va{};
    res::ResourceView vb{};
    res::lookup(a, &va);
    res::lookup(b, &vb);
    check(va.data[0] == 0x11 && vb.data[0] == 0x22, "each thread wrote its own buffer");
    check(res::dirty_generation(a) == 200 && res::dirty_generation(b) == 200,
          "dirty generation counted every unlock");
}

void test_invalid_creates() {
    CPUContext c = make_ctx(kDevice);
    c.rdx = 0;
    c.r8 = 16;
    c.r9 = 1;
    set_stack_arg(c, 0, 0);
    set_stack_arg(c, 1, 21);
    set_stack_arg(c, 2, 0);
    set_stack_arg(c, 3, Guest::va(kOut));
    check(call_dev(&res::create_texture, c) == kInvalidCall, "zero width texture is rejected");

    CPUContext c2 = make_ctx(kDevice);
    c2.rdx = 40000;
    c2.r8 = 16;
    c2.r9 = 1;
    set_stack_arg(c2, 0, 0);
    set_stack_arg(c2, 1, 21);
    set_stack_arg(c2, 2, 0);
    set_stack_arg(c2, 3, Guest::va(kOut));
    check(call_dev(&res::create_texture, c2) == kInvalidCall, "40000 px wide texture is rejected");

    CPUContext c3 = make_ctx(kDevice);
    c3.rdx = 16;
    c3.r8 = 16;
    c3.r9 = 1;
    set_stack_arg(c3, 0, 0);
    set_stack_arg(c3, 1, 21);
    set_stack_arg(c3, 2, 0);
    set_stack_arg(c3, 3, 0);
    check(call_dev(&res::create_texture, c3) == kInvalidCall, "null out pointer is rejected");
}

}  // namespace

int main() {
    Guest guest;
    g = &guest;

    test_format_table();
    test_texture_layout();
    test_lock_unlock();
    test_volume();
    test_buffers();
    test_copies();
    test_surface_aliasing();
    test_shaders();
    test_declaration();
    test_private_data_and_targets();
    test_threads();
    test_invalid_creates();

    outlast_dump_d3d_res_calls();

    std::printf("%d passed, %d failed\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
