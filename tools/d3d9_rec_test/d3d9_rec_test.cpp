// Host test for the D3D9 draw recorder (shims/d3d9_recorder.cpp).
//
// Build and run:
//   clang++ -std=c++20 -U__ANDROID__ -Ishims -Iruntime -Wall -Wextra -Werror -pthread \
//     tools/d3d9_rec_test/d3d9_rec_test.cpp shims/d3d9_recorder.cpp shims/d3d9_state.cpp \
//     shims/d3d9_resources.cpp -o build/d3d9_rec_test && ./build/d3d9_rec_test
//
// Guest memory is faked like tools/d3d9_state_test: a host buffer is installed
// as g_mem_base, so kBase + offset is a guest address. Draws go through a small
// device vtable built with rec_method<>, so the thunk and the dispatch table are
// covered too.

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../../runtime/cpu_context.h"
#include "../../shims/d3d9_recorder.h"
#include "../../shims/d3d9_resources.h"
#include "../../shims/d3d9_state.h"

namespace {

using outlast::CPUContext;
namespace rec = outlast::shims::d3d9rec;
namespace res = outlast::shims::d3d9res;
namespace st = outlast::shims::d3d9;

extern "C" void outlast_dump_d3d_rec_calls() noexcept;

constexpr uint64_t kBase = outlast::OL_IMAGE_BASE;
constexpr uint32_t kS_OK = 0;

constexpr uint64_t kOut = 0x1000;
constexpr uint64_t kDecl = 0x2000;
constexpr uint64_t kVsCode = 0x2100;
constexpr uint64_t kPsCode = 0x2200;
constexpr uint64_t kViewport = 0x2300;
constexpr uint64_t kScissor = 0x2400;
constexpr uint64_t kUpVerts = 0x100000;
constexpr uint64_t kUpIndices = 0x180000;
constexpr uint64_t kStack = 0x1C0000;
constexpr size_t kMemSize = 0x200000;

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
    static uint64_t va(uint64_t off) { return kBase + off; }
    uint8_t* at(uint64_t off) { return &mem[static_cast<size_t>(off)]; }
};

Guest* g = nullptr;

// ---- device object and vtable ---------------------------------------------
uint64_t g_device_vtbl[128];
uint64_t g_device_obj[1];  // offset 0 must be the vtable pointer

CPUContext make_ctx(uint64_t self) {
    CPUContext c{};
    c.rsp = Guest::va(kStack);
    c.rcx = self;
    return c;
}

void set_stack_arg(CPUContext& c, uint32_t index, uint64_t value) {
    std::memcpy(outlast::mem_translate(c.rsp + 0x28 + 8ULL * index), &value, sizeof(value));
}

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

uint64_t device_va() { return reinterpret_cast<uint64_t>(g_device_obj); }

// ---- resource helpers -----------------------------------------------------
uint64_t create_decl() {
    // Two D3DVERTEXELEMENT9 entries plus the 0xFF terminator.
    uint8_t elems[24];
    std::memset(elems, 0, sizeof(elems));
    // {Stream=0, Offset=0, Type=2 (FLOAT3), Method=0, Usage=0 (POSITION), UsageIndex=0}
    elems[4] = 2;
    // {Stream=0, Offset=12, Type=1 (FLOAT2), Method=0, Usage=5 (TEXCOORD), UsageIndex=0}
    elems[8 + 2] = 12;
    elems[8 + 4] = 1;
    elems[8 + 6] = 5;
    // Terminator.
    elems[16] = 0xFF;
    std::memcpy(g->at(kDecl), elems, sizeof(elems));

    CPUContext c = make_ctx(device_va());
    c.rdx = Guest::va(kDecl);
    c.r8 = Guest::va(kOut);
    g->put<uint64_t>(kOut, 0);
    check(call_dev(&res::create_vertex_declaration, c) == kS_OK, "CreateVertexDeclaration S_OK");
    return g->get<uint64_t>(kOut);
}

uint64_t create_shader(bool vertex) {
    const uint64_t at = vertex ? kVsCode : kPsCode;
    const uint32_t version = vertex ? 0xFFFE0101u : 0xFFFF0101u;
    g->put<uint32_t>(at + 0, version);
    g->put<uint32_t>(at + 4, 0x02000001u);  // one instruction-ish dword
    g->put<uint32_t>(at + 8, 0x0000FFFFu);  // end token

    CPUContext c = make_ctx(device_va());
    c.rdx = Guest::va(at);
    c.r8 = Guest::va(kOut);
    g->put<uint64_t>(kOut, 0);
    const uint32_t hr = call_dev(vertex ? &res::create_vertex_shader : &res::create_pixel_shader, c);
    check(hr == kS_OK, vertex ? "CreateVertexShader S_OK" : "CreatePixelShader S_OK");
    return g->get<uint64_t>(kOut);
}

uint64_t create_vb(uint32_t length, uint32_t fvf) {
    CPUContext c = make_ctx(device_va());
    c.rdx = length;
    c.r8 = 0;
    c.r9 = fvf;
    set_stack_arg(c, 0, 0);  // pool
    set_stack_arg(c, 1, Guest::va(kOut));
    g->put<uint64_t>(kOut, 0);
    check(call_dev(&res::create_vertex_buffer, c) == kS_OK, "CreateVertexBuffer S_OK");
    return g->get<uint64_t>(kOut);
}

uint64_t create_ib(uint32_t length, uint32_t format) {
    CPUContext c = make_ctx(device_va());
    c.rdx = length;
    c.r8 = 0;
    c.r9 = format;
    set_stack_arg(c, 0, 0);  // pool
    set_stack_arg(c, 1, Guest::va(kOut));
    g->put<uint64_t>(kOut, 0);
    check(call_dev(&res::create_index_buffer, c) == kS_OK, "CreateIndexBuffer S_OK");
    return g->get<uint64_t>(kOut);
}

uint64_t create_texture(uint32_t w, uint32_t h, uint32_t format) {
    CPUContext c = make_ctx(device_va());
    c.rdx = w;
    c.r8 = h;
    c.r9 = 1;  // levels
    set_stack_arg(c, 0, 0);   // usage
    set_stack_arg(c, 1, format);
    set_stack_arg(c, 2, 0);   // pool
    set_stack_arg(c, 3, Guest::va(kOut));
    g->put<uint64_t>(kOut, 0);
    check(call_dev(&res::create_texture, c) == kS_OK, "CreateTexture S_OK");
    return g->get<uint64_t>(kOut);
}

uint64_t create_rt(uint32_t w, uint32_t h, uint32_t format) {
    CPUContext c = make_ctx(device_va());
    c.rdx = w;
    c.r8 = h;
    c.r9 = format;
    set_stack_arg(c, 3, Guest::va(kOut));
    g->put<uint64_t>(kOut, 0);
    check(call_dev(&res::create_render_target, c) == kS_OK, "CreateRenderTarget S_OK");
    return g->get<uint64_t>(kOut);
}

uint64_t create_depth(uint32_t w, uint32_t h, uint32_t format) {
    CPUContext c = make_ctx(device_va());
    c.rdx = w;
    c.r8 = h;
    c.r9 = format;
    set_stack_arg(c, 3, Guest::va(kOut));
    g->put<uint64_t>(kOut, 0);
    check(call_dev(&res::create_depth_stencil_surface, c) == kS_OK, "CreateDepthStencilSurface S_OK");
    return g->get<uint64_t>(kOut);
}

// ---- state helpers --------------------------------------------------------
void set_render_state(uint32_t state, uint32_t value) {
    CPUContext c = make_ctx(device_va());
    c.rdx = state;
    c.r8 = value;
    (void)call_dev(&st::device_set_render_state, c);
}

void set_viewport(uint32_t x, uint32_t y, uint32_t w, uint32_t h, float min_z, float max_z) {
    g->put<uint32_t>(kViewport + 0, x);
    g->put<uint32_t>(kViewport + 4, y);
    g->put<uint32_t>(kViewport + 8, w);
    g->put<uint32_t>(kViewport + 12, h);
    g->put<float>(kViewport + 16, min_z);
    g->put<float>(kViewport + 20, max_z);
    CPUContext c = make_ctx(device_va());
    c.rdx = Guest::va(kViewport);
    (void)call_dev(&st::device_set_viewport, c);
}

void set_scissor(int32_t l, int32_t t, int32_t r, int32_t b) {
    g->put<int32_t>(kScissor + 0, l);
    g->put<int32_t>(kScissor + 4, t);
    g->put<int32_t>(kScissor + 8, r);
    g->put<int32_t>(kScissor + 12, b);
    CPUContext c = make_ctx(device_va());
    c.rdx = Guest::va(kScissor);
    (void)call_dev(&st::device_set_scissor_rect, c);
}

void set_texture(uint32_t stage, uint64_t texture) {
    CPUContext c = make_ctx(device_va());
    c.rdx = stage;
    c.r8 = texture;
    (void)call_dev(&st::device_set_texture, c);
}

void set_sampler(uint32_t sampler, uint32_t type, uint32_t value) {
    CPUContext c = make_ctx(device_va());
    c.rdx = sampler;
    c.r8 = type;
    c.r9 = value;
    (void)call_dev(&st::device_set_sampler_state, c);
}

void set_stream(uint32_t stream, uint64_t buffer, uint32_t offset, uint32_t stride) {
    CPUContext c = make_ctx(device_va());
    c.rdx = stream;
    c.r8 = buffer;
    c.r9 = offset;
    set_stack_arg(c, 0, stride);
    (void)call_dev(&st::device_set_stream_source, c);
}

void set_indices(uint64_t buffer) {
    CPUContext c = make_ctx(device_va());
    c.rdx = buffer;
    (void)call_dev(&st::device_set_indices, c);
}

void set_decl(uint64_t decl) {
    CPUContext c = make_ctx(device_va());
    c.rdx = decl;
    (void)call_dev(&st::device_set_vertex_declaration, c);
}

void set_vs(uint64_t shader) {
    CPUContext c = make_ctx(device_va());
    c.rdx = shader;
    (void)call_dev(&st::device_set_vertex_shader, c);
}

void set_ps(uint64_t shader) {
    CPUContext c = make_ctx(device_va());
    c.rdx = shader;
    (void)call_dev(&st::device_set_pixel_shader, c);
}

void set_render_target(uint32_t index, uint64_t surface) {
    CPUContext c = make_ctx(device_va());
    c.rdx = index;
    c.r8 = surface;
    (void)call_dev(&res::set_render_target, c);
}

void set_depth_surface(uint64_t surface) {
    CPUContext c = make_ctx(device_va());
    c.rdx = surface;
    (void)call_dev(&res::set_depth_stencil_surface, c);
}

void set_vs_constant_f(uint32_t start, uint32_t count) {
    // One float4 per register, taken from the fake guest image.
    std::memset(g->at(kUpIndices), 0x11, 16u * 4u);
    CPUContext c = make_ctx(device_va());
    c.rdx = start;
    c.r8 = Guest::va(kUpIndices);
    c.r9 = count;
    (void)call_dev(&st::device_set_vertex_shader_constant_f, c);
}

// ---- draw helpers ---------------------------------------------------------
uint32_t draw_primitive(uint32_t type, uint32_t start, uint32_t count) {
    CPUContext c = make_ctx(device_va());
    c.rdx = type;
    c.r8 = start;
    c.r9 = count;
    return call_slot(device_va(), 81, c);
}

uint32_t draw_indexed(uint32_t type, uint32_t base, uint32_t min_v, uint32_t num_v,
                      uint32_t start_index, uint32_t prim_count) {
    CPUContext c = make_ctx(device_va());
    c.rdx = type;
    c.r8 = base;
    c.r9 = min_v;
    set_stack_arg(c, 0, num_v);
    set_stack_arg(c, 1, start_index);
    set_stack_arg(c, 2, prim_count);
    return call_slot(device_va(), 82, c);
}

uint32_t draw_up(uint32_t type, uint32_t prim_count, uint64_t data, uint32_t stride) {
    CPUContext c = make_ctx(device_va());
    c.rdx = type;
    c.r8 = prim_count;
    c.r9 = data;
    set_stack_arg(c, 0, stride);
    return call_slot(device_va(), 83, c);
}

uint32_t draw_indexed_up(uint32_t type, uint32_t min_v, uint32_t num_v, uint32_t prim_count,
                         uint64_t indices, uint32_t index_format, uint64_t vertices,
                         uint32_t stride) {
    CPUContext c = make_ctx(device_va());
    c.rdx = type;
    c.r8 = min_v;
    c.r9 = num_v;
    set_stack_arg(c, 0, prim_count);
    set_stack_arg(c, 1, indices);
    set_stack_arg(c, 2, index_format);
    set_stack_arg(c, 3, vertices);
    set_stack_arg(c, 4, stride);
    return call_slot(device_va(), 84, c);
}

uint32_t process_vertices() {
    CPUContext c = make_ctx(device_va());
    return call_slot(device_va(), 85, c);
}

// Clear is not in this test's vtable: call the recorder hook directly with the
// registers Clear would have.
void clear(uint32_t count, uint64_t rects, uint32_t flags, uint32_t color, float z,
           uint32_t stencil) {
    CPUContext c = make_ctx(device_va());
    c.rdx = count;
    c.r8 = rects;
    c.r9 = flags;
    // Color is argument 4, Z (a float) argument 5, Stencil argument 6.
    set_stack_arg(c, 0, color);
    uint32_t z_bits = 0;
    std::memcpy(&z_bits, &z, sizeof(z_bits));
    set_stack_arg(c, 1, z_bits);
    set_stack_arg(c, 2, stencil);
    rec::notify_clear(&c);
}

// ---- trace capture --------------------------------------------------------
// trace_shim_msg() calls this weak symbol, so the test sees every [D3DREC] and
// [D3DSHADER] line the recorder writes.
std::mutex g_lines_mutex;
std::vector<std::string> g_lines;

bool lines_contain(const std::string& needle) {
    std::lock_guard<std::mutex> guard(g_lines_mutex);
    for (const auto& line : g_lines) {
        if (line.find(needle) != std::string::npos) {
            return true;
        }
    }
    return false;
}

size_t count_lines(const std::string& needle) {
    std::lock_guard<std::mutex> guard(g_lines_mutex);
    size_t n = 0;
    for (const auto& line : g_lines) {
        if (line.find(needle) != std::string::npos) {
            ++n;
        }
    }
    return n;
}

void clear_lines() {
    std::lock_guard<std::mutex> guard(g_lines_mutex);
    g_lines.clear();
}

void print_first(const std::string& needle, const char* label) {
    std::lock_guard<std::mutex> guard(g_lines_mutex);
    for (const auto& line : g_lines) {
        if (line.find(needle) != std::string::npos) {
            std::printf("    %s %s\n", label, line.c_str());
            return;
        }
    }
}

// ---- scene setup ----------------------------------------------------------
struct Scene {
    uint64_t decl = 0;
    uint64_t vs = 0;
    uint64_t ps = 0;
    uint64_t vb = 0;
    uint64_t ib = 0;
    uint64_t tex = 0;
    uint64_t rt = 0;
    uint64_t depth = 0;
};

Scene g_scene;

void build_scene() {
    g_scene.decl = create_decl();
    g_scene.vs = create_shader(true);
    g_scene.ps = create_shader(false);
    g_scene.vb = create_vb(4096, 0);
    g_scene.ib = create_ib(2048, 102);  // D3DFMT_INDEX32
    g_scene.tex = create_texture(256, 256, 21);
    g_scene.rt = create_rt(800, 600, 22);
    g_scene.depth = create_depth(800, 600, 75);

    set_decl(g_scene.decl);
    set_vs(g_scene.vs);
    set_ps(g_scene.ps);
    set_stream(0, g_scene.vb, 16, 32);
    set_indices(g_scene.ib);
    set_texture(0, g_scene.tex);
    set_sampler(0, 1, 2);   // ADDRESSU = CLAMP
    set_sampler(0, 5, 2);   // MAGFILTER = LINEAR
    set_sampler(0, 6, 2);   // MINFILTER = LINEAR
    set_sampler(0, 7, 2);   // MIPFILTER = LINEAR
    set_sampler(0, 10, 4);  // MAXANISOTROPY
    set_render_target(0, g_scene.rt);
    set_depth_surface(g_scene.depth);
    set_viewport(10, 20, 800, 600, 0.1f, 0.9f);
    set_scissor(0, 0, 640, 480);

    set_render_state(7, 1);     // ZENABLE
    set_render_state(14, 1);    // ZWRITEENABLE
    set_render_state(23, 8);    // ZFUNC = ALWAYS
    set_render_state(22, 1);    // CULLMODE = NONE
    set_render_state(27, 1);    // ALPHABLENDENABLE
    set_render_state(19, 5);    // SRCBLEND
    set_render_state(20, 6);    // DESTBLEND
    set_render_state(171, 1);   // BLENDOP = ADD
    set_render_state(15, 1);    // ALPHATESTENABLE
    set_render_state(24, 128);  // ALPHAREF
    set_render_state(25, 8);    // ALPHAFUNC
    set_render_state(168, 0xF); // COLORWRITEENABLE
    set_render_state(52, 1);    // STENCILENABLE
    set_render_state(53, 1);    // STENCILFAIL
    set_render_state(54, 2);    // STENCILZFAIL
    set_render_state(55, 3);    // STENCILPASS
    set_render_state(56, 4);    // STENCILFUNC
    set_render_state(57, 7);    // STENCILREF
    set_render_state(58, 0xFF); // STENCILMASK
    set_render_state(59, 0x0F); // STENCILWRITEMASK
    set_render_state(174, 1);   // SCISSORTESTENABLE
    set_render_state(8, 2);     // FILLMODE
    set_render_state(194, 1);   // SRGBWRITEENABLE
}

// ---- tests ----------------------------------------------------------------
void test_draw_records() {
    std::printf("-- draw records\n");
    rec::recorder_reset();

    // Distinct UP payloads so the arena copy can be checked byte for byte.
    for (uint32_t i = 0; i < 384; ++i) {
        *g->at(kUpVerts + i) = static_cast<uint8_t>(i * 7 + 1);
    }
    for (uint32_t i = 0; i < 24; ++i) {
        *g->at(kUpIndices + i) = static_cast<uint8_t>(0xF0 + i);
    }

    check(draw_primitive(4, 6, 10) == kS_OK, "DrawPrimitive returns S_OK");
    check(draw_indexed(4, 100, 0, 50, 3, 7) == kS_OK, "DrawIndexedPrimitive returns S_OK");
    check(draw_up(4, 4, Guest::va(kUpVerts), 32) == kS_OK, "DrawPrimitiveUP returns S_OK");
    check(draw_indexed_up(4, 0, 12, 2, Guest::va(kUpIndices), 102, Guest::va(kUpVerts), 32) == kS_OK,
          "DrawIndexedPrimitiveUP returns S_OK");
    check(process_vertices() == kS_OK, "ProcessVertices returns S_OK");

    const uint32_t before = rec::recorder_stats().draws[0];
    (void)draw_primitive(4, 0, 1);
    check(rec::recorder_stats().draws[0] == before + 1, "draw counter increments");

    rec::notify_present();
    rec::FrameRecording* f = rec::recorder_peek_last_frame();
    check(f != nullptr, "peek returns the finished frame");
    if (f == nullptr) {
        return;
    }
    check(f->frame_index == 0, "first frame has frame_index 0");
    check(f->draws.size() == 5, "five draws in the frame");

    if (f->draws.size() != 5) {
        return;
    }
    for (uint32_t i = 0; i < 5; ++i) {
        check(f->draws[i].sequence == i, "draw sequence matches its index");
    }

    const rec::DrawRecord& d0 = f->draws[0];
    check(d0.kind == static_cast<uint32_t>(rec::DrawKind::Primitive), "record 0 kind Primitive");
    check(d0.primitive_type == 4, "record 0 primitive type");
    check(d0.start_vertex == 6, "record 0 start vertex");
    check(d0.primitive_count == 10, "record 0 primitive count");
    check(d0.flags == 0, "record 0 has no UP flag");
    check(d0.vertex_shader == g_scene.vs, "record 0 vertex shader pointer");
    check(d0.vertex_shader_hash != 0, "record 0 vertex shader hash");
    check(d0.vertex_shader_version == 0xFFFE0101u, "record 0 vertex shader version");
    check(d0.pixel_shader == g_scene.ps, "record 0 pixel shader pointer");
    check(d0.pixel_shader_hash != 0, "record 0 pixel shader hash");
    check(d0.pixel_shader_version == 0xFFFF0101u, "record 0 pixel shader version");
    check(d0.vertex_declaration == g_scene.decl, "record 0 declaration pointer");
    check(d0.vertex_declaration_hash != 0, "record 0 declaration hash");
    check(d0.decl_valid == 1, "record 0 declaration valid");
    check(d0.vertex_declaration_elements == 3, "record 0 declaration has 2 elements + terminator");
    check(d0.stream_count == 1, "record 0 stream count");
    check(d0.streams[0].buffer == g_scene.vb, "record 0 stream buffer");
    check(d0.streams[0].offset == 16, "record 0 stream offset");
    check(d0.streams[0].stride == 32, "record 0 stream stride");
    check(d0.streams[0].valid == 1, "record 0 stream valid");
    check(d0.streams[0].size_bytes == 4096, "record 0 stream size");
    check(d0.streams[1].buffer == 0, "record 0 unused stream empty");
    check(d0.index_buffer == g_scene.ib, "record 0 index buffer pointer");
    check(d0.index_buffer_valid == 1, "record 0 index buffer valid");
    check(d0.index_buffer_format == 102, "record 0 index buffer format");
    check(d0.bound_samplers == 1u, "record 0 bound sampler mask");
    check(d0.textures[0].texture == g_scene.tex, "record 0 texture pointer");
    check(d0.textures[0].format == 21, "record 0 texture format");
    check(d0.textures[0].width == 256, "record 0 texture width");
    check(d0.textures[0].height == 256, "record 0 texture height");
    check(d0.textures[0].levels == 1, "record 0 texture levels");
    check(d0.textures[0].valid == 1, "record 0 texture valid");
    check(d0.samplers[0].address_u == 2, "record 0 sampler address U");
    check(d0.samplers[0].mag_filter == 2, "record 0 sampler mag filter");
    check(d0.samplers[0].min_filter == 2, "record 0 sampler min filter");
    check(d0.samplers[0].mip_filter == 2, "record 0 sampler mip filter");
    check(d0.samplers[0].max_anisotropy == 4, "record 0 sampler anisotropy");
    check(d0.render_target == g_scene.rt, "record 0 render target");
    check(d0.render_target_valid == 1, "record 0 render target valid");
    check(d0.rt_width == 800 && d0.rt_height == 600, "record 0 render target size");
    check(d0.rt_format == 22, "record 0 render target format");
    check(d0.depth_surface == g_scene.depth, "record 0 depth surface");
    check(d0.depth_valid == 1, "record 0 depth valid");
    check(d0.depth_width == 800 && d0.depth_height == 600, "record 0 depth size");
    check(d0.viewport_x == 10 && d0.viewport_y == 20, "record 0 viewport origin");
    check(d0.viewport_width == 800 && d0.viewport_height == 600, "record 0 viewport size");
    check(std::fabs(d0.viewport_min_z - 0.1f) < 1e-6f, "record 0 viewport min z");
    check(std::fabs(d0.viewport_max_z - 0.9f) < 1e-6f, "record 0 viewport max z");
    check(d0.scissor[0] == 0 && d0.scissor[1] == 0 && d0.scissor[2] == 640 && d0.scissor[3] == 480,
          "record 0 scissor");
    check(d0.rs.zenable == 1, "record 0 ZENABLE");
    check(d0.rs.z_write_enable == 1, "record 0 ZWRITEENABLE");
    check(d0.rs.zfunc == 8, "record 0 ZFUNC");
    check(d0.rs.cull_mode == 1, "record 0 CULLMODE");
    check(d0.rs.alpha_blend_enable == 1, "record 0 ALPHABLENDENABLE");
    check(d0.rs.src_blend == 5 && d0.rs.dest_blend == 6, "record 0 blend factors");
    check(d0.rs.blend_op == 1, "record 0 BLENDOP");
    check(d0.rs.alpha_test_enable == 1 && d0.rs.alpha_ref == 128 && d0.rs.alpha_func == 8,
          "record 0 alpha test state");
    check(d0.rs.color_write_enable == 0xF, "record 0 COLORWRITEENABLE");
    check(d0.rs.stencil_enable == 1 && d0.rs.stencil_fail == 1 && d0.rs.stencil_zfail == 2 &&
              d0.rs.stencil_pass == 3 && d0.rs.stencil_func == 4 && d0.rs.stencil_ref == 7 &&
              d0.rs.stencil_mask == 0xFF && d0.rs.stencil_write_mask == 0x0F,
          "record 0 stencil states");
    check(d0.rs.scissor_test_enable == 1, "record 0 SCISSORTESTENABLE");
    check(d0.rs.fill_mode == 2, "record 0 FILLMODE");
    check(d0.rs.srgb_write_enable == 1, "record 0 SRGBWRITEENABLE");

    const rec::DrawRecord& d1 = f->draws[1];
    check(d1.kind == static_cast<uint32_t>(rec::DrawKind::IndexedPrimitive), "record 1 kind");
    check(d1.base_vertex == 100, "record 1 base vertex");
    check(d1.min_vertex == 0, "record 1 min vertex");
    check(d1.num_vertices == 50, "record 1 num vertices");
    check(d1.start_index == 3, "record 1 start index");
    check(d1.primitive_count == 7, "record 1 primitive count");

    const rec::DrawRecord& d2 = f->draws[2];
    check(d2.kind == static_cast<uint32_t>(rec::DrawKind::PrimitiveUp), "record 2 kind");
    check(d2.primitive_count == 4, "record 2 primitive count");
    check((d2.flags & rec::kDrawUsesUP) != 0, "record 2 UP flag");
    check(d2.up_vertex_bytes == 384, "record 2 UP vertex bytes (3*4 verts * 32)");
    check(d2.up_index_bytes == 0, "record 2 has no UP index data");

    const rec::DrawRecord& d3 = f->draws[3];
    check(d3.kind == static_cast<uint32_t>(rec::DrawKind::IndexedPrimitiveUp), "record 3 kind");
    check(d3.min_vertex == 0 && d3.num_vertices == 12, "record 3 index range");
    check(d3.primitive_count == 2, "record 3 primitive count");
    check(d3.index_format == 102, "record 3 index format");
    check(d3.up_vertex_bytes == 384, "record 3 UP vertex bytes");
    check(d3.up_index_bytes == 24, "record 3 UP index bytes (6 indices * 4)");
    check(f->draws[4].kind == static_cast<uint32_t>(rec::DrawKind::Primitive), "record 4 is the extra draw");
    check(f->draws[4].primitive_count == 1, "record 4 primitive count");

    // Arena layout: d2 vertices, then d3 vertices, then d3 indices.
    check(f->arena.size() == 384 + 384 + 24, "arena holds all UP bytes");
    check(d2.up_vertex_offset == 0, "record 2 UP offset");
    check(d3.up_vertex_offset == 384, "record 3 vertex offset");
    check(d3.up_index_offset == 384 + 384, "record 3 index offset");
    bool vtx_ok = f->arena.size() >= 384;
    for (uint32_t i = 0; vtx_ok && i < 384; ++i) {
        if (f->arena[i] != static_cast<uint8_t>(i * 7 + 1)) {
            vtx_ok = false;
        }
    }
    check(vtx_ok, "UP vertex bytes copied exactly");
    bool idx_ok = f->arena.size() >= 384 + 384 + 24;
    for (uint32_t i = 0; idx_ok && i < 24; ++i) {
        if (f->arena[d3.up_index_offset + i] != static_cast<uint8_t>(0xF0 + i)) {
            idx_ok = false;
        }
    }
    check(idx_ok, "UP index bytes copied exactly");
    check(f->flags == 0, "frame has no flags");
    check(f->dropped_draws == 0, "frame dropped no draws");

    // Constant generations: equal between two draws, higher after a Set.
    check(d0.vs_const_generation == d1.vs_const_generation, "VS constant generation stable in a frame");
    const uint64_t gen_before = d1.vs_const_generation;
    set_vs_constant_f(0, 2);
    (void)draw_primitive(4, 0, 1);
    rec::notify_present();
    f = rec::recorder_peek_last_frame();
    check(f != nullptr && f->draws.size() == 1, "second frame recorded");
    if (f != nullptr && f->draws.size() == 1) {
        check(f->draws[0].vs_const_generation == gen_before + 1,
              "VS constant generation bumped by SetVertexShaderConstantF");
        check(f->draws[0].ps_const_generation == d1.ps_const_generation,
              "PS constant generation unchanged");
    }
}

void test_clear_record() {
    std::printf("-- clear record\n");
    rec::recorder_reset();
    int32_t rects[2][4] = {{1, 2, 3, 4}, {5, 6, 7, 8}};
    std::memcpy(g->at(kScissor), rects, sizeof(rects));

    clear(2, Guest::va(kScissor), 7, 0xFF010203, 0.5f, 9);
    rec::notify_present();

    rec::FrameRecording* f = rec::recorder_peek_last_frame();
    check(f != nullptr, "clear-only frame published");
    if (f == nullptr) {
        return;
    }
    check(f->clears.size() == 1, "one clear recorded");
    if (f->clears.size() != 1) {
        return;
    }
    const rec::ClearRecord& c = f->clears[0];
    check(c.flags == 7, "clear flags");
    check(c.color == 0xFF010203u, "clear color");
    check(std::fabs(c.z - 0.5f) < 1e-6f, "clear z");
    check(c.stencil == 9, "clear stencil");
    check(c.rect_count == 2, "clear rect count");
    check(c.rects[0][0] == 1 && c.rects[0][3] == 4, "clear rect 0");
    check(c.rects[1][0] == 5 && c.rects[1][3] == 8, "clear rect 1");
    check(f->draws.empty(), "clear-only frame has no draws");
}

void test_frame_queue() {
    std::printf("-- frame queue\n");
    rec::recorder_reset();
    const rec::RecorderStats before = rec::recorder_stats();

    uint64_t newest_index = 0;
    for (int i = 0; i < 5; ++i) {
        (void)draw_primitive(4, 0, 1);
        rec::notify_present();
        const rec::FrameRecording* p = rec::recorder_peek_last_frame();
        if (p != nullptr) {
            newest_index = p->frame_index;
        }
    }
    const rec::RecorderStats after = rec::recorder_stats();
    check(after.frames_dropped >= before.frames_dropped + 2, "old frames dropped when the queue is full");

    rec::FrameRecording* last = rec::recorder_peek_last_frame();
    check(last != nullptr, "peek after presents");
    if (last != nullptr) {
        check(last->frame_index == newest_index, "peek returns the newest finished frame");
    }

    int popped = 0;
    rec::FrameRecording* frame = rec::recorder_pop_frame();
    while (frame != nullptr) {
        ++popped;
        rec::recorder_release_frame(frame);
        frame = rec::recorder_pop_frame();
    }
    check(popped == 3, "queue holds at most 3 frames");
    check(rec::recorder_pop_frame() == nullptr, "queue is empty after consuming");

    // An idle Present must not push recorded frames out of the queue.
    (void)draw_primitive(4, 0, 1);
    rec::notify_present();
    const uint64_t dropped_before = rec::recorder_stats().frames_dropped;
    rec::notify_present();
    rec::notify_present();
    check(rec::recorder_stats().frames_dropped == dropped_before, "empty frames are not queued");
    rec::FrameRecording* idle = rec::recorder_pop_frame();
    check(idle != nullptr && !idle->draws.empty(), "recorded frame survives idle presents");
    if (idle != nullptr) {
        rec::recorder_release_frame(idle);
    }
}

void test_limits() {
    std::printf("-- limits\n");
    rec::recorder_reset();
    rec::recorder_set_frame_limits_for_test(2, 64);

    (void)draw_primitive(4, 0, 1);
    (void)draw_primitive(4, 0, 1);
    (void)draw_primitive(4, 0, 1);  // over the 2-draw cap
    rec::notify_present();
    rec::FrameRecording* f = rec::recorder_peek_last_frame();
    check(f != nullptr, "capped frame published");
    if (f != nullptr) {
        check(f->draws.size() == 2, "draw cap keeps 2 records");
        check(f->dropped_draws == 1, "draw cap counts the dropped draw");
        check((f->flags & rec::kFrameDroppedDraws) != 0, "draw cap sets the frame flag");
    }

    // Arena cap: 384 bytes of UP data do not fit in 64 bytes.
    rec::recorder_set_frame_limits_for_test(100, 64);
    (void)draw_up(4, 4, Guest::va(kUpVerts), 32);
    rec::notify_present();
    f = rec::recorder_peek_last_frame();
    check(f != nullptr, "arena-capped frame published");
    if (f != nullptr && f->draws.size() == 1) {
        check(f->arena.empty(), "arena stayed empty");
        check(f->draws[0].up_vertex_bytes == 0, "dropped UP data is not referenced");
        check((f->draws[0].flags & rec::kDrawUPDropped) != 0, "draw marks the dropped UP data");
        check((f->flags & rec::kFrameArenaOverflow) != 0, "arena overflow sets the frame flag");
        check(f->dropped_arena_bytes == 384, "arena overflow counts the dropped bytes");
    } else {
        check(false, "arena-capped frame has one draw");
    }

    rec::recorder_set_frame_limits_for_test(0, 0);  // back to the defaults
}

void test_summary() {
    std::printf("-- summary text\n");
    rec::FrameRecording f;
    f.frame_index = 42;
    f.dropped_draws = 3;
    f.dropped_arena_bytes = 100;

    auto add = [&](uint64_t vs, uint64_t ps, uint64_t decl, uint32_t type, uint32_t prims,
                   uint32_t tex, uint32_t format, uint32_t zenable, uint32_t blend) {
        rec::DrawRecord d;
        d.vertex_shader_hash = vs;
        d.pixel_shader_hash = ps;
        d.vertex_declaration_hash = decl;
        d.primitive_type = type;
        d.primitive_count = prims;
        d.textures[0].texture = tex;
        d.textures[0].format = format;
        d.textures[0].valid = tex != 0 ? 1 : 0;
        d.render_target = 0x1000;
        d.render_target_valid = 1;
        d.rt_width = 800;
        d.rt_height = 600;
        d.rs.zenable = zenable;
        d.rs.z_write_enable = 1;
        d.rs.zfunc = 4;
        d.rs.alpha_blend_enable = blend;
        d.rs.src_blend = 2;
        d.rs.dest_blend = 1;
        d.rs.blend_op = 1;
        if (type == 3) {
            d.flags |= rec::kDrawUsesUP;
        }
        f.draws.push_back(d);
    };
    // Combo A: 3 draws, combo B: 2 draws.
    add(0xAAAA, 0xBBBB, 0xCCCC, 4, 10, 0x100, 21, 1, 0);
    add(0xAAAA, 0xBBBB, 0xCCCC, 4, 10, 0x100, 21, 1, 0);
    add(0xAAAA, 0xBBBB, 0xCCCC, 3, 5, 0x100, 21, 1, 0);
    add(0xDDDD, 0xEEEE, 0xCCCC, 4, 2, 0x200, 22, 1, 1);
    add(0xDDDD, 0xEEEE, 0xCCCC, 4, 2, 0, 0, 1, 1);

    const std::string s = rec::build_frame_summary(f);
    check(s.find("frame=42") != std::string::npos, "summary has the frame index");
    check(s.find("draws=5") != std::string::npos, "summary has the draw count");
    check(s.find("tris=24") != std::string::npos, "summary counts triangles");
    check(s.find("up=yes") != std::string::npos, "summary says UP data was used");
    check(s.find("combos=2") != std::string::npos, "summary counts distinct combos");
    check(s.find("tex=2") != std::string::npos, "summary counts distinct textures");
    check(s.find("types{3=1,4=4}") != std::string::npos, "summary counts draws by primitive type");
    check(s.find("rt{800x600=5}") != std::string::npos, "summary lists render target sizes");
    check(s.find("texfmt{21=3,22=1}") != std::string::npos, "summary lists texture formats by use");
    check(s.find("drops{draws=3 arena_bytes=100 flags=0}") != std::string::npos,
          "summary lists the drop counters");
    const size_t a = s.find("vs=000000000000aaaa");
    const size_t b = s.find("vs=000000000000dddd");
    check(a != std::string::npos && b != std::string::npos && a < b,
          "summary ranks the most used combo first");
    check(s.find("n=3") != std::string::npos, "summary shows the combo count");
    check(s.find("states{") != std::string::npos, "summary has the state histogram");
}

void test_threads() {
    std::printf("-- threads\n");
    rec::recorder_reset();
    const rec::RecorderStats before = rec::recorder_stats();

    std::atomic<int> ready{0};
    auto draw_worker = [&]() {
        ready.fetch_add(1);
        while (ready.load() < 4) {
            std::this_thread::yield();
        }
        for (int i = 0; i < 2000; ++i) {
            (void)draw_primitive(4, 0, 1);
        }
    };
    auto state_worker = [&]() {
        ready.fetch_add(1);
        while (ready.load() < 4) {
            std::this_thread::yield();
        }
        for (uint32_t i = 0; i < 3000; ++i) {
            set_render_state(23, (i % 8) + 1);
            set_texture(0, (i % 2 == 0) ? g_scene.tex : 0);
        }
    };
    std::vector<std::thread> threads;
    threads.emplace_back(draw_worker);
    threads.emplace_back(draw_worker);
    threads.emplace_back(state_worker);
    threads.emplace_back(state_worker);
    for (auto& t : threads) {
        t.join();
    }

    const rec::RecorderStats after = rec::recorder_stats();
    check(after.draws[0] == before.draws[0] + 4000, "all draws counted under contention");
    rec::notify_present();
    rec::FrameRecording* f = rec::recorder_peek_last_frame();
    check(f != nullptr, "hammer frame published");
    if (f != nullptr) {
        check(f->draws.size() == 4000, "hammer frame holds every draw");
        check(f->frame_index >= 1, "hammer frame has an index");
    }
}

void test_diagnostics() {
    std::printf("-- diagnostics lines\n");
    rec::recorder_reset();
    clear_lines();

    // A new shader and a new declaration, so the first-seen lines must appear.
    g->put<uint32_t>(kVsCode + 0, 0xFFFE0101u);
    g->put<uint32_t>(kVsCode + 4, 0x03000042u);
    g->put<uint32_t>(kVsCode + 8, 0x0000FFFFu);
    CPUContext c = make_ctx(device_va());
    c.rdx = Guest::va(kVsCode);
    c.r8 = Guest::va(kOut);
    g->put<uint64_t>(kOut, 0);
    const uint32_t hr = call_dev(&res::create_vertex_shader, c);
    check(hr == kS_OK, "second vertex shader created");
    const uint64_t fresh_vs = g->get<uint64_t>(kOut);

    uint8_t elems[24];
    std::memset(elems, 0, sizeof(elems));
    elems[4] = 2;                 // FLOAT3 position
    elems[8 + 2] = 12;
    elems[8 + 4] = 1;             // FLOAT2 texcoord
    elems[8 + 6] = 5;
    elems[16] = 0xFF;             // Stream = 0xFF marks the terminator
    elems[16 + 4] = 17;           // D3DDECLTYPE_UNUSED
    std::memcpy(g->at(kDecl + 0x40), elems, sizeof(elems));
    CPUContext d = make_ctx(device_va());
    d.rdx = Guest::va(kDecl + 0x40);
    d.r8 = Guest::va(kOut);
    g->put<uint64_t>(kOut, 0);
    check(call_dev(&res::create_vertex_declaration, d) == kS_OK, "second declaration created");
    const uint64_t fresh_decl = g->get<uint64_t>(kOut);

    set_vs(fresh_vs);
    set_decl(fresh_decl);
    (void)draw_indexed(4, 0, 0, 12, 0, 2);
    rec::notify_present();

    check(count_lines("[D3DSHADER] vs hash=") == 1, "one vs first-seen line");
    check(count_lines("[D3DSHADER] ps hash=") == 0, "the old pixel shader is not reported again");
    check(lines_contain("first_seen_frame=") && lines_contain("bytes="), "shader line has bytes and frame");
    check(count_lines("[D3DSHADER] decl hash=") == 1, "one declaration line");
    check(lines_contain("s0 o0 t2 m0 u0 i0"), "declaration line lists the elements");

    // The same shader again must not log a second time.
    (void)draw_indexed(4, 0, 0, 12, 0, 2);
    rec::notify_present();
    check(count_lines("[D3DSHADER] vs hash=") == 1, "shader line is written once only");

    // Every 300th Present writes the frame summary.
    const uint64_t presents = rec::recorder_stats().presents;
    const uint32_t need = static_cast<uint32_t>(300 - (presents % 300));
    for (uint32_t i = 0; i < need; ++i) {
        (void)draw_primitive(4, 0, 1);
        rec::notify_present();
    }
    check(count_lines("[D3DREC] frame=") >= 1, "a D3DREC summary appears every 300 presents");
    check(lines_contain("combos=") && lines_contain("types{"), "the D3DREC summary has the frame content");
    print_first("[D3DSHADER] vs hash=", "shader:");
    print_first("[D3DSHADER] decl hash=", "decl:  ");
    print_first("[D3DREC] frame=", "frame: ");

    // The stall dump.
    clear_lines();
    outlast_dump_d3d_rec_calls();
    check(count_lines("[D3DREC] draws 81=") == 1, "dump prints one counter line");
    check(count_lines("[D3DREC] frame=") == 1, "dump prints the last frame summary");

    // Leave the shared state as the other tests expect it.
    set_vs(g_scene.vs);
    set_decl(g_scene.decl);
}

void test_perf() {
    std::printf("-- performance\n");
    rec::recorder_reset();
    rec::recorder_set_frame_limits_for_test(0, 0);

    constexpr int kDraws = 1000000;
    constexpr int kPerFrame = 5000;
    auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < kDraws; ++i) {
        (void)draw_indexed(4, 0, 0, 50, 0, 7);
        if ((i + 1) % kPerFrame == 0) {
            rec::notify_present();
        }
    }
    auto end = std::chrono::steady_clock::now();
    const double ns = std::chrono::duration<double, std::nano>(end - start).count();
    std::printf("    %d draws in %.1f ms = %.1f ns/draw (Present every %d draws)\n", kDraws,
                ns / 1e6, ns / kDraws, kPerFrame);
    check(rec::recorder_stats().presents >= 200, "perf run presented its frames");

    // Cost breakdown of the two pieces under the draw path.
    start = std::chrono::steady_clock::now();
    uint64_t sink = 0;
    for (int i = 0; i < kDraws; ++i) {
        st::DrawDeviceState s{};
        (void)st::device_draw_state(&s);
        sink += s.fvf;
    }
    end = std::chrono::steady_clock::now();
    std::printf("    device_draw_state: %.1f ns/call\n",
                std::chrono::duration<double, std::nano>(end - start).count() / kDraws);
    start = std::chrono::steady_clock::now();
    for (int i = 0; i < kDraws; ++i) {
        res::ResourceView v{};
        if (res::lookup(g_scene.vs, &v)) {
            sink += v.dirty_generation;
        }
    }
    end = std::chrono::steady_clock::now();
    std::printf("    resource lookup: %.1f ns/call\n",
                std::chrono::duration<double, std::nano>(end - start).count() / kDraws);
    start = std::chrono::steady_clock::now();
    {
        std::mutex m;
        for (int i = 0; i < kDraws; ++i) {
            std::lock_guard<std::mutex> guard(m);
        }
    }
    end = std::chrono::steady_clock::now();
    std::printf("    mutex lock/unlock: %.1f ns\n",
                std::chrono::duration<double, std::nano>(end - start).count() / kDraws);
    check(sink != 0xFFFFFFFFu, "breakdown sink stays in range");
}

}  // namespace

// Provides the weak hook that trace_shim_msg() calls.
extern "C" void outlast_write_iat_trace_line(const char* line) noexcept {
    if (line == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> guard(g_lines_mutex);
    g_lines.emplace_back(line);
}

int main() {
    Guest guest;
    g = &guest;

    std::memset(g_device_vtbl, 0, sizeof(g_device_vtbl));
    g_device_vtbl[81] = rec::rec_method<&rec::draw_primitive>();
    g_device_vtbl[82] = rec::rec_method<&rec::draw_indexed_primitive>();
    g_device_vtbl[83] = rec::rec_method<&rec::draw_primitive_up>();
    g_device_vtbl[84] = rec::rec_method<&rec::draw_indexed_primitive_up>();
    g_device_vtbl[85] = rec::rec_method<&rec::process_vertices>();
    g_device_obj[0] = reinterpret_cast<uint64_t>(g_device_vtbl);

    build_scene();
    test_draw_records();
    test_clear_record();
    test_frame_queue();
    test_limits();
    test_summary();
    test_threads();
    test_diagnostics();
    test_perf();

    std::printf("%d passed, %d failed\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
