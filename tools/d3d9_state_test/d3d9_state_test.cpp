// Host test for the stateful IDirect3DDevice9 layer (shims/d3d9_state.cpp).
//
// Build and run:
//   clang++ -std=c++20 -Ishims -Iruntime -Wall -Wextra -Werror -pthread \
//     tools/d3d9_state_test/d3d9_state_test.cpp shims/d3d9_state.cpp \
//     -o build/d3d9_state_test && ./build/d3d9_state_test
//
// Guest memory is faked the same way as tools/eh_throw_test: a host buffer is
// installed as g_mem_base, so kBase + offset is a guest address.

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

#include "../../runtime/cpu_context.h"
#include "../../shims/d3d9_state.h"

namespace {

using outlast::CPUContext;
namespace d3d = outlast::shims::d3d9;

constexpr uint64_t kBase = outlast::OL_IMAGE_BASE;
constexpr uint32_t kS_OK = 0;
constexpr uint32_t kInvalidCall = 0x8876086CUL;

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

// Scratch areas inside the fake guest image.
constexpr uint64_t kBufA = 0x1000;
constexpr uint64_t kBufB = 0x2000;
constexpr uint64_t kBufC = 0x3000;
constexpr uint64_t kStack = 0x8000;

struct Guest {
    std::vector<uint8_t> mem;

    explicit Guest(size_t bytes) {
        mem.assign(bytes, 0);
        outlast::g_mem_base = mem.data();
        outlast::g_mem_span = mem.size();
    }
    template <typename T>
    void put(uint64_t off, T v) {
        std::memcpy(&mem[off], &v, sizeof(T));
    }
    template <typename T>
    T get(uint64_t off) const {
        T v{};
        std::memcpy(&v, &mem[off], sizeof(T));
        return v;
    }
    static uint64_t va(uint64_t off) { return kBase + off; }
};

Guest* g_guest = nullptr;

// A context with a guest stack; rcx is the fake device pointer.
CPUContext make_ctx(uint64_t device = 0x1234) {
    CPUContext c{};
    c.rsp = Guest::va(kStack);
    c.rcx = device;
    return c;
}

void set_stack_arg(CPUContext& c, uint32_t index, uint64_t value) {
    std::memcpy(outlast::mem_translate(c.rsp + 0x28 + 8ULL * index), &value, sizeof(value));
}

// ---- small wrappers ------------------------------------------------------

uint32_t rs_get(uint32_t index, uint32_t* status = nullptr) {
    CPUContext c = make_ctx();
    c.rdx = index;
    c.r8 = Guest::va(kBufC);
    d3d::device_get_render_state(&c);
    if (status != nullptr) *status = static_cast<uint32_t>(c.rax);
    return g_guest->get<uint32_t>(kBufC);
}

uint32_t sampler_get(uint32_t sampler, uint32_t type, uint32_t* status = nullptr) {
    CPUContext c = make_ctx();
    c.rdx = sampler;
    c.r8 = type;
    c.r9 = Guest::va(kBufC);
    d3d::device_get_sampler_state(&c);
    if (status != nullptr) *status = static_cast<uint32_t>(c.rax);
    return g_guest->get<uint32_t>(kBufC);
}

uint32_t tex_stage_get(uint32_t stage, uint32_t type, uint32_t* status = nullptr) {
    CPUContext c = make_ctx();
    c.rdx = stage;
    c.r8 = type;
    c.r9 = Guest::va(kBufC);
    d3d::device_get_texture_stage_state(&c);
    if (status != nullptr) *status = static_cast<uint32_t>(c.rax);
    return g_guest->get<uint32_t>(kBufC);
}

// Calls a method through the object's own vtable (slot lookup + dispatch table).
uint64_t call_vtable_slot(uint64_t object_va, uint32_t slot, CPUContext& c) {
    uint64_t vtbl = outlast::mem_read<uint64_t>(object_va);
    if (vtbl == 0) return ~0ULL;
    const uint64_t fn_va = reinterpret_cast<const uint64_t*>(vtbl)[slot];
    outlast::LiftedFunc fn = outlast::g_func_table.lookup(fn_va);
    if (fn == nullptr) return ~0ULL;
    fn(&c);
    return c.rax;
}

}  // namespace

extern "C" void outlast_dump_d3d_state_calls() noexcept;

int main() {
    Guest guest(0x10000);
    g_guest = &guest;
    std::printf("d3d9 device state test\n");

    // ---- 1. D3D9 power-on defaults -------------------------------------
    {
        struct Expect {
            uint32_t index;
            uint32_t value;
            const char* name;
        };
        const Expect kDefaults[] = {
            {7, 1, "ZENABLE = TRUE"},
            {8, 3, "FILLMODE = SOLID"},
            {9, 2, "SHADEMODE = GOURAUD"},
            {14, 1, "ZWRITEENABLE = TRUE"},
            {15, 0, "ALPHATESTENABLE = FALSE"},
            {19, 2, "SRCBLEND = ONE"},
            {20, 1, "DESTBLEND = ZERO"},
            {22, 3, "CULLMODE = CCW"},
            {23, 4, "ZFUNC = LESSEQUAL"},
            {24, 0, "ALPHAREF = 0"},
            {25, 8, "ALPHAFUNC = ALWAYS"},
            {27, 0, "ALPHABLENDENABLE = FALSE"},
            {52, 0, "STENCILENABLE = FALSE"},
            {136, 1, "CLIPPING = TRUE"},
            {137, 1, "LIGHTING = TRUE"},
            {168, 0xF, "COLORWRITEENABLE = 0xF"},
            {171, 1, "BLENDOP = ADD"},
            {174, 0, "SCISSORTESTENABLE = FALSE"},
            {195, 0, "DEPTHBIAS = 0"},
            {175, 0, "SLOPESCALEDEPTHBIAS = 0"},
        };
        bool defaults_ok = true;
        for (const auto& d : kDefaults) {
            uint32_t status = 0;
            const uint32_t got = rs_get(d.index, &status);
            if (status != kS_OK || got != d.value) {
                std::printf("  default %s: got 0x%x want 0x%x\n", d.name, got, d.value);
                defaults_ok = false;
            }
        }
        check(defaults_ok, "render state defaults match D3D9");

        check(sampler_get(0, 1) == 1, "sampler 0 ADDRESSU = WRAP");
        check(sampler_get(0, 2) == 1, "sampler 0 ADDRESSV = WRAP");
        check(sampler_get(0, 3) == 1, "sampler 0 ADDRESSW = WRAP");
        check(sampler_get(0, 5) == 1, "sampler 0 MAGFILTER = POINT");
        check(sampler_get(0, 6) == 1, "sampler 0 MINFILTER = POINT");
        check(sampler_get(0, 7) == 0, "sampler 0 MIPFILTER = NONE");
        check(sampler_get(0, 4) == 0, "sampler 0 BORDERCOLOR = 0");
        check(sampler_get(0, 10) == 1, "sampler 0 MAXANISOTROPY = 1");
        check(sampler_get(259, 1) == 1, "vertex sampler 259 ADDRESSU = WRAP");

        // Identity transforms.
        CPUContext c = make_ctx();
        c.rdx = 2;  // D3DTS_VIEW
        c.r8 = Guest::va(kBufA);
        d3d::device_get_transform(&c);
        const float* m = reinterpret_cast<const float*>(guest.mem.data() + kBufA);
        bool identity = (c.rax == kS_OK);
        for (int i = 0; i < 16 && identity; ++i) {
            const float want = (i % 5 == 0) ? 1.0f : 0.0f;
            identity = (m[i] == want);
        }
        check(identity, "VIEW transform defaults to identity");
        check(g_guest->get<uint32_t>(kBufA) == 0x3F800000U, "identity matrix [0][0] is the float 1.0f");

        // Viewport and scissor.
        c = make_ctx();
        c.rdx = Guest::va(kBufA);
        d3d::device_get_viewport(&c);
        check(c.rax == kS_OK && g_guest->get<uint32_t>(kBufA + 0) == 0 &&
                  g_guest->get<uint32_t>(kBufA + 4) == 0 &&
                  g_guest->get<uint32_t>(kBufA + 8) == 1280 &&
                  g_guest->get<uint32_t>(kBufA + 12) == 720 &&
                  g_guest->get<float>(kBufA + 16) == 0.0f &&
                  g_guest->get<float>(kBufA + 20) == 1.0f,
              "viewport default 0,0,1280,720,0,1");

        c = make_ctx();
        c.rdx = Guest::va(kBufA);
        d3d::device_get_scissor_rect(&c);
        check(g_guest->get<int32_t>(kBufA + 0) == 0 && g_guest->get<int32_t>(kBufA + 4) == 0 &&
                  g_guest->get<int32_t>(kBufA + 8) == 1280 && g_guest->get<int32_t>(kBufA + 12) == 720,
              "scissor default 0,0,1280,720");

        c = make_ctx();
        d3d::device_get_available_texture_mem(&c);
        check(c.rax == 1024ULL * 1024ULL * 1024ULL, "GetAvailableTextureMem = 1 GiB");

        c = make_ctx();
        d3d::device_test_cooperative_level(&c);
        check(c.rax == kS_OK, "TestCooperativeLevel = S_OK");

        c = make_ctx();
        d3d::device_show_cursor(&c);
        check(c.rax == 0, "ShowCursor returns 0");

        c = make_ctx();
        d3d::device_get_software_vertex_processing(&c);
        check(c.rax == 0, "software vertex processing is off by default");

        c = make_ctx();
        d3d::device_get_npatch_mode(&c);
        check(c.xmm[0].f32[0] == 0.0f, "NPatch mode defaults to 0");

        c = make_ctx();
        c.r8 = Guest::va(kBufA);
        c.rdx = 0;  // iSwapChain
        d3d::device_get_display_mode(&c);
        check(c.rax == kS_OK && g_guest->get<uint32_t>(kBufA + 0) == 1280 &&
                  g_guest->get<uint32_t>(kBufA + 4) == 720 &&
                  g_guest->get<uint32_t>(kBufA + 8) == 60 &&
                  g_guest->get<uint32_t>(kBufA + 12) == 22,
              "GetDisplayMode = 1280x720@60 X8R8G8B8");
    }

    // ---- 2. set/get round trips ----------------------------------------
    {
        // Viewport.
        CPUContext c = make_ctx();
        guest.put<uint32_t>(kBufA + 0, 10);
        guest.put<uint32_t>(kBufA + 4, 20);
        guest.put<uint32_t>(kBufA + 8, 640);
        guest.put<uint32_t>(kBufA + 12, 480);
        guest.put<float>(kBufA + 16, 0.25f);
        guest.put<float>(kBufA + 20, 0.75f);
        c.rdx = Guest::va(kBufA);
        d3d::device_set_viewport(&c);
        check(c.rax == kS_OK, "SetViewport returns S_OK");
        c = make_ctx();
        c.rdx = Guest::va(kBufB);
        d3d::device_get_viewport(&c);
        check(g_guest->get<uint32_t>(kBufB + 0) == 10 && g_guest->get<uint32_t>(kBufB + 8) == 640 &&
                  g_guest->get<float>(kBufB + 16) == 0.25f && g_guest->get<float>(kBufB + 20) == 0.75f,
              "viewport round trip");

        // Scissor.
        c = make_ctx();
        guest.put<int32_t>(kBufA + 0, 1);
        guest.put<int32_t>(kBufA + 4, 2);
        guest.put<int32_t>(kBufA + 8, 3);
        guest.put<int32_t>(kBufA + 12, 4);
        c.rdx = Guest::va(kBufA);
        d3d::device_set_scissor_rect(&c);
        c = make_ctx();
        c.rdx = Guest::va(kBufB);
        d3d::device_get_scissor_rect(&c);
        check(g_guest->get<int32_t>(kBufB + 0) == 1 && g_guest->get<int32_t>(kBufB + 12) == 4,
              "scissor rect round trip");

        // Material: 68 bytes.
        c = make_ctx();
        for (uint32_t i = 0; i < 68; ++i) guest.put<uint8_t>(kBufA + i, static_cast<uint8_t>(i * 3 + 1));
        c.rdx = Guest::va(kBufA);
        d3d::device_set_material(&c);
        check(c.rax == kS_OK, "SetMaterial returns S_OK");
        c = make_ctx();
        c.rdx = Guest::va(kBufB);
        d3d::device_get_material(&c);
        bool material_ok = true;
        for (uint32_t i = 0; i < 68; ++i) {
            if (g_guest->get<uint8_t>(kBufB + i) != static_cast<uint8_t>(i * 3 + 1)) material_ok = false;
        }
        check(material_ok, "material round trip (68 bytes)");

        // Lights: index 3 and index 200 (grow on demand), enable flags.
        for (uint32_t index : {3U, 200U}) {
            c = make_ctx();
            for (uint32_t i = 0; i < 104; ++i) guest.put<uint8_t>(kBufA + i, static_cast<uint8_t>(i + index));
            c.rdx = index;
            c.r8 = Guest::va(kBufA);
            d3d::device_set_light(&c);
            check(c.rax == kS_OK, "SetLight returns S_OK");
            c = make_ctx();
            c.rdx = index;
            c.r8 = Guest::va(kBufB);
            d3d::device_get_light(&c);
            bool light_ok = true;
            for (uint32_t i = 0; i < 104; ++i) {
                if (g_guest->get<uint8_t>(kBufB + i) != static_cast<uint8_t>(i + index)) light_ok = false;
            }
            check(light_ok, "light round trip (104 bytes)");
            c = make_ctx();
            c.rdx = index;
            c.r8 = 1;
            d3d::device_light_enable(&c);
            c = make_ctx();
            c.rdx = index;
            c.r8 = Guest::va(kBufB);
            d3d::device_get_light_enable(&c);
            check(g_guest->get<uint32_t>(kBufB) == 1, "LightEnable round trip");
        }
        c = make_ctx();
        c.rdx = 256;  // out of range
        c.r8 = Guest::va(kBufA);
        d3d::device_get_light(&c);
        check(c.rax == kInvalidCall, "GetLight(256) returns INVALIDCALL");

        // Clip plane.
        c = make_ctx();
        guest.put<float>(kBufA + 0, 1.5f);
        guest.put<float>(kBufA + 4, -2.5f);
        guest.put<float>(kBufA + 8, 3.5f);
        guest.put<float>(kBufA + 12, 4.5f);
        c.rdx = 2;
        c.r8 = Guest::va(kBufA);
        d3d::device_set_clip_plane(&c);
        c = make_ctx();
        c.rdx = 2;
        c.r8 = Guest::va(kBufB);
        d3d::device_get_clip_plane(&c);
        check(g_guest->get<float>(kBufB + 0) == 1.5f && g_guest->get<float>(kBufB + 12) == 4.5f,
              "clip plane round trip");
        c = make_ctx();
        c.rdx = 6;
        c.r8 = Guest::va(kBufA);
        d3d::device_set_clip_plane(&c);
        check(c.rax == kInvalidCall, "SetClipPlane(6) returns INVALIDCALL");

        // Render state.
        c = make_ctx();
        c.rdx = 171;
        c.r8 = 5;
        d3d::device_set_render_state(&c);
        check(c.rax == kS_OK && rs_get(171) == 5, "render state round trip");
        c = make_ctx();
        c.rdx = 210;
        d3d::device_set_render_state(&c);
        check(c.rax == kInvalidCall, "SetRenderState(210) returns INVALIDCALL");
        c = make_ctx();
        c.rdx = 210;
        c.r8 = Guest::va(kBufC);
        d3d::device_get_render_state(&c);
        check(c.rax == kInvalidCall, "GetRenderState(210) returns INVALIDCALL");
        c = make_ctx();
        c.rdx = 7;
        c.r8 = 0;  // null out pointer
        d3d::device_get_render_state(&c);
        check(c.rax == kInvalidCall, "GetRenderState with a null pointer returns INVALIDCALL");

        // Clip status.
        c = make_ctx();
        guest.put<uint32_t>(kBufA + 0, 0xABC);
        guest.put<uint32_t>(kBufA + 4, 0xDEF);
        c.rdx = Guest::va(kBufA);
        d3d::device_set_clip_status(&c);
        check(c.rax == kS_OK, "SetClipStatus returns S_OK");
        c = make_ctx();
        c.rdx = Guest::va(kBufB);
        d3d::device_get_clip_status(&c);
        check(g_guest->get<uint32_t>(kBufB + 0) == 0xABC && g_guest->get<uint32_t>(kBufB + 4) == 0xDEF,
              "clip status round trip");

        // Textures.
        struct TexCase {
            uint32_t stage;
            uint64_t value;
            bool valid;
        };
        const TexCase kTexCases[] = {{0, 0x1111, true}, {15, 0x2222, true}, {257, 0x3333, true},
                                     {260, 0x4444, true}, {16, 0, false}, {256, 0, false}};
        for (const auto& t : kTexCases) {
            c = make_ctx();
            c.rdx = t.stage;
            c.r8 = t.value;
            d3d::device_set_texture(&c);
            if (!t.valid) {
                check(c.rax == kInvalidCall, "SetTexture with a bad stage returns INVALIDCALL");
                c = make_ctx();
                c.rdx = t.stage;
                c.r8 = Guest::va(kBufB);
                d3d::device_get_texture(&c);
                check(c.rax == kInvalidCall, "GetTexture with a bad stage returns INVALIDCALL");
                continue;
            }
            check(c.rax == kS_OK, "SetTexture returns S_OK");
            c = make_ctx();
            c.rdx = t.stage;
            c.r8 = Guest::va(kBufB);
            d3d::device_get_texture(&c);
            check(g_guest->get<uint64_t>(kBufB) == t.value, "texture round trip");
        }

        // Texture stage state.
        c = make_ctx();
        c.rdx = 3;
        c.r8 = 8;
        c.r9 = 42;
        d3d::device_set_texture_stage_state(&c);
        check(c.rax == kS_OK && tex_stage_get(3, 8) == 42, "texture stage state round trip");
        c = make_ctx();
        c.rdx = 8;
        c.r8 = 1;
        c.r9 = 0;
        d3d::device_set_texture_stage_state(&c);
        check(c.rax == kInvalidCall, "SetTextureStageState(stage 8) returns INVALIDCALL");
        c = make_ctx();
        c.rdx = 0;
        c.r8 = 33;
        c.r9 = 0;
        d3d::device_set_texture_stage_state(&c);
        check(c.rax == kInvalidCall, "SetTextureStageState(type 33) returns INVALIDCALL");

        // Sampler state.
        c = make_ctx();
        c.rdx = 257;
        c.r8 = 6;
        c.r9 = 3;
        d3d::device_set_sampler_state(&c);
        check(c.rax == kS_OK && sampler_get(257, 6) == 3, "sampler state round trip (vertex sampler)");
        c = make_ctx();
        c.rdx = 16;
        c.r8 = 6;
        c.r9 = 3;
        d3d::device_set_sampler_state(&c);
        check(c.rax == kInvalidCall, "SetSamplerState(sampler 16) returns INVALIDCALL");
        c = make_ctx();
        c.rdx = 0;
        c.r8 = 14;
        c.r9 = 3;
        d3d::device_set_sampler_state(&c);
        check(c.rax == kInvalidCall, "SetSamplerState(type 14) returns INVALIDCALL");

        // ValidateDevice.
        c = make_ctx();
        guest.put<uint32_t>(kBufC, 0);
        c.rdx = Guest::va(kBufC);
        d3d::device_validate_device(&c);
        check(c.rax == kS_OK && g_guest->get<uint32_t>(kBufC) == 1, "ValidateDevice writes 1 pass");

        // Software vertex processing and NPatch mode.
        c = make_ctx();
        c.rdx = 1;
        d3d::device_set_software_vertex_processing(&c);
        c = make_ctx();
        d3d::device_get_software_vertex_processing(&c);
        check(c.rax == 1, "software vertex processing round trip");

        c = make_ctx();
        c.xmm[1].f32[0] = 3.5f;  // Win64: rcx=this, float arg1 in xmm1
        d3d::device_set_npatch_mode(&c);
        c = make_ctx();
        d3d::device_get_npatch_mode(&c);
        check(c.xmm[0].f32[0] == 3.5f, "NPatch mode round trip");

        // Pointers: declaration, FVF, shaders, indices, buffers.
        c = make_ctx();
        c.rdx = 0xF00D;
        d3d::device_set_vertex_declaration(&c);
        c = make_ctx();
        c.rdx = Guest::va(kBufB);
        d3d::device_get_vertex_declaration(&c);
        check(g_guest->get<uint64_t>(kBufB) == 0xF00D, "vertex declaration round trip");

        c = make_ctx();
        c.rdx = 0x112;
        d3d::device_set_fvf(&c);
        c = make_ctx();
        c.rdx = Guest::va(kBufB);
        d3d::device_get_fvf(&c);
        check(g_guest->get<uint32_t>(kBufB) == 0x112, "FVF round trip");

        c = make_ctx();
        c.rdx = 0xBEEF;
        d3d::device_set_vertex_shader(&c);
        c = make_ctx();
        c.rdx = Guest::va(kBufB);
        d3d::device_get_vertex_shader(&c);
        check(g_guest->get<uint64_t>(kBufB) == 0xBEEF, "vertex shader round trip");

        c = make_ctx();
        c.rdx = 0xCAFE;
        d3d::device_set_pixel_shader(&c);
        c = make_ctx();
        c.rdx = Guest::va(kBufB);
        d3d::device_get_pixel_shader(&c);
        check(g_guest->get<uint64_t>(kBufB) == 0xCAFE, "pixel shader round trip");

        c = make_ctx();
        c.rdx = 0xABCD;
        d3d::device_set_indices(&c);
        c = make_ctx();
        c.rdx = Guest::va(kBufB);
        d3d::device_get_indices(&c);
        check(g_guest->get<uint64_t>(kBufB) == 0xABCD, "index buffer round trip");

        // Stream source: buffer, offset, stride.
        c = make_ctx();
        c.rdx = 4;
        c.r8 = 0x7777;
        c.r9 = 128;
        set_stack_arg(c, 0, 32);  // arg4 = Stride
        d3d::device_set_stream_source(&c);
        check(c.rax == kS_OK, "SetStreamSource returns S_OK");
        c = make_ctx();
        c.rdx = 4;
        c.r8 = Guest::va(kBufA);
        c.r9 = Guest::va(kBufA + 8);
        set_stack_arg(c, 0, Guest::va(kBufA + 12));
        d3d::device_get_stream_source(&c);
        check(c.rax == kS_OK && g_guest->get<uint64_t>(kBufA) == 0x7777 &&
                  g_guest->get<uint32_t>(kBufA + 8) == 128 && g_guest->get<uint32_t>(kBufA + 12) == 32,
              "stream source round trip (buffer, offset, stride)");
        c = make_ctx();
        c.rdx = 16;
        c.r8 = 0;
        c.r9 = 0;
        d3d::device_set_stream_source(&c);
        check(c.rax == kInvalidCall, "SetStreamSource(stream 16) returns INVALIDCALL");

        c = make_ctx();
        c.rdx = 1;
        c.r8 = 0x80000001U;  // D3DSTREAMSOURCE_INDEXEDDATA | 1
        d3d::device_set_stream_source_freq(&c);
        c = make_ctx();
        c.rdx = 1;
        c.r8 = Guest::va(kBufB);
        d3d::device_get_stream_source_freq(&c);
        check(g_guest->get<uint32_t>(kBufB) == 0x80000001U, "stream source freq round trip");
    }

    // ---- 3. shader constants -------------------------------------------
    {
        // VS float4, start register 5, count 3.
        for (uint32_t i = 0; i < 12; ++i) g_guest->put<float>(kBufA + i * 4, 100.0f + static_cast<float>(i));
        CPUContext c = make_ctx();
        c.rdx = 5;
        c.r8 = Guest::va(kBufA);
        c.r9 = 3;
        d3d::device_set_vertex_shader_constant_f(&c);
        check(c.rax == kS_OK, "SetVertexShaderConstantF(start 5, count 3) returns S_OK");
        c = make_ctx();
        c.rdx = 5;
        c.r8 = Guest::va(kBufB);
        c.r9 = 3;
        d3d::device_get_vertex_shader_constant_f(&c);
        bool vs_f_ok = (c.rax == kS_OK);
        for (uint32_t i = 0; i < 12; ++i) {
            if (g_guest->get<float>(kBufB + i * 4) != 100.0f + static_cast<float>(i)) vs_f_ok = false;
        }
        check(vs_f_ok, "VS float constants round trip with start register 5 and count 3");

        // The registers below the start must stay at their default (0).
        c = make_ctx();
        c.rdx = 4;
        c.r8 = Guest::va(kBufB);
        c.r9 = 1;
        d3d::device_get_vertex_shader_constant_f(&c);
        check(g_guest->get<float>(kBufB) == 0.0f, "VS float register 4 stays untouched");

        // Out of range.
        c = make_ctx();
        c.rdx = 255;
        c.r8 = Guest::va(kBufA);
        c.r9 = 2;
        d3d::device_set_vertex_shader_constant_f(&c);
        check(c.rax == kInvalidCall, "VS float constants past register 255 return INVALIDCALL");
        c = make_ctx();
        c.rdx = 0;
        c.r8 = Guest::va(kBufB);
        c.r9 = 257;
        d3d::device_get_vertex_shader_constant_f(&c);
        check(c.rax == kInvalidCall, "VS float constant read of 257 registers returns INVALIDCALL");

        // VS int4 constants.
        for (uint32_t i = 0; i < 8; ++i) g_guest->put<int32_t>(kBufA + i * 4, -10 - static_cast<int32_t>(i));
        c = make_ctx();
        c.rdx = 2;
        c.r8 = Guest::va(kBufA);
        c.r9 = 2;
        d3d::device_set_vertex_shader_constant_i(&c);
        c = make_ctx();
        c.rdx = 2;
        c.r8 = Guest::va(kBufB);
        c.r9 = 2;
        d3d::device_get_vertex_shader_constant_i(&c);
        check(c.rax == kS_OK && g_guest->get<int32_t>(kBufB + 0) == -10 &&
                  g_guest->get<int32_t>(kBufB + 28) == -17,
              "VS int constants round trip");
        c = make_ctx();
        c.rdx = 15;
        c.r8 = Guest::va(kBufA);
        c.r9 = 2;
        d3d::device_set_vertex_shader_constant_i(&c);
        check(c.rax == kInvalidCall, "VS int constants past register 15 return INVALIDCALL");

        // VS bool constants.
        for (uint32_t i = 0; i < 3; ++i) g_guest->put<uint32_t>(kBufA + i * 4, 1);
        c = make_ctx();
        c.rdx = 13;
        c.r8 = Guest::va(kBufA);
        c.r9 = 3;
        d3d::device_set_vertex_shader_constant_b(&c);
        c = make_ctx();
        c.rdx = 13;
        c.r8 = Guest::va(kBufB);
        c.r9 = 3;
        d3d::device_get_vertex_shader_constant_b(&c);
        check(c.rax == kS_OK && g_guest->get<uint32_t>(kBufB) == 1 &&
                  g_guest->get<uint32_t>(kBufB + 8) == 1,
              "VS bool constants round trip at start 13");
        c = make_ctx();
        c.rdx = 14;
        c.r8 = Guest::va(kBufA);
        c.r9 = 3;
        d3d::device_set_vertex_shader_constant_b(&c);
        check(c.rax == kInvalidCall, "VS bool constants past register 15 return INVALIDCALL");

        // PS float4 constants: 224 registers.
        for (uint32_t i = 0; i < 8; ++i) g_guest->put<float>(kBufA + i * 4, 7.0f + static_cast<float>(i));
        c = make_ctx();
        c.rdx = 200;
        c.r8 = Guest::va(kBufA);
        c.r9 = 2;
        d3d::device_set_pixel_shader_constant_f(&c);
        check(c.rax == kS_OK, "PS float constants accept register 200");
        c = make_ctx();
        c.rdx = 200;
        c.r8 = Guest::va(kBufB);
        c.r9 = 2;
        d3d::device_get_pixel_shader_constant_f(&c);
        check(g_guest->get<float>(kBufB + 0) == 7.0f && g_guest->get<float>(kBufB + 28) == 14.0f,
              "PS float constants round trip");
        c = make_ctx();
        c.rdx = 222;
        c.r8 = Guest::va(kBufA);
        c.r9 = 4;
        d3d::device_set_pixel_shader_constant_f(&c);
        check(c.rax == kInvalidCall, "PS float constants past register 223 return INVALIDCALL");

        // PS int and bool constants.
        for (uint32_t i = 0; i < 4; ++i) g_guest->put<int32_t>(kBufA + i * 4, 5 + static_cast<int32_t>(i));
        c = make_ctx();
        c.rdx = 1;
        c.r8 = Guest::va(kBufA);
        c.r9 = 1;
        d3d::device_set_pixel_shader_constant_i(&c);
        c = make_ctx();
        c.rdx = 1;
        c.r8 = Guest::va(kBufB);
        c.r9 = 1;
        d3d::device_get_pixel_shader_constant_i(&c);
        check(c.rax == kS_OK && g_guest->get<int32_t>(kBufB + 12) == 8, "PS int constants round trip");

        for (uint32_t i = 0; i < 2; ++i) g_guest->put<uint32_t>(kBufA + i * 4, 0);
        c = make_ctx();
        c.rdx = 15;
        c.r8 = Guest::va(kBufA);
        c.r9 = 2;
        d3d::device_set_pixel_shader_constant_b(&c);
        check(c.rax == kInvalidCall, "PS bool constants past register 15 return INVALIDCALL");
    }

    // ---- 4. MultiplyTransform ------------------------------------------
    {
        // stored = diag(2,3,4,1); given = translation(5,6,7) in row 3.
        float a[16] = {2, 0, 0, 0, 0, 3, 0, 0, 0, 0, 4, 0, 0, 0, 0, 1};
        float b[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 5, 6, 7, 1};
        std::memcpy(g_guest->mem.data() + kBufA, a, sizeof(a));
        std::memcpy(g_guest->mem.data() + kBufB, b, sizeof(b));
        CPUContext c = make_ctx();
        c.rdx = 3;  // D3DTS_PROJECTION
        c.r8 = Guest::va(kBufA);
        d3d::device_set_transform(&c);
        c = make_ctx();
        c.rdx = 3;
        c.r8 = Guest::va(kBufB);
        d3d::device_multiply_transform(&c);
        check(c.rax == kS_OK, "MultiplyTransform returns S_OK");
        c = make_ctx();
        c.rdx = 3;
        c.r8 = Guest::va(kBufC);
        d3d::device_get_transform(&c);
        const float* m = reinterpret_cast<const float*>(g_guest->mem.data() + kBufC);
        check(m[0] == 2.0f && m[5] == 3.0f && m[10] == 4.0f, "multiply keeps the diagonal");
        check(m[12] == 5.0f && m[13] == 6.0f && m[14] == 7.0f,
              "multiply applies stored * given (given translation lands in the 4th row)");
        check(m[15] == 1.0f, "multiply keeps the w row");

        // Bad transform index.
        c = make_ctx();
        c.rdx = 4;
        c.r8 = Guest::va(kBufA);
        d3d::device_set_transform(&c);
        check(c.rax == kInvalidCall, "SetTransform(4) returns INVALIDCALL");
    }

    // ---- 5. state blocks ------------------------------------------------
    {
        const uint64_t device_va = 0x5150;
        // ALL: capture, change, apply.
        CPUContext c = make_ctx(device_va);
        c.rdx = 137;  // LIGHTING
        c.r8 = 0;
        d3d::device_set_render_state(&c);
        c = make_ctx(device_va);
        c.rdx = 1;  // D3DSBT_ALL
        c.r8 = Guest::va(kBufA);
        d3d::device_create_state_block(&c);
        check(c.rax == kS_OK, "CreateStateBlock(ALL) returns S_OK");
        const uint64_t block_a = g_guest->get<uint64_t>(kBufA);
        check(block_a != 0, "CreateStateBlock writes the block pointer");

        c = make_ctx(device_va);
        c.rdx = 137;
        c.r8 = 1;
        d3d::device_set_render_state(&c);
        check(rs_get(137) == 1, "state changed after CreateStateBlock");

        c = make_ctx(device_va);
        c.rcx = block_a;
        const uint64_t apply_rc = call_vtable_slot(block_a, 5, c);
        check(apply_rc == kS_OK, "state block Apply through its vtable returns S_OK");
        check(rs_get(137) == 0, "Apply restores the captured render state");

        // GetDevice through the block vtable.
        c = make_ctx(device_va);
        c.rcx = block_a;
        c.rdx = Guest::va(kBufB);
        check(call_vtable_slot(block_a, 3, c) == kS_OK, "state block GetDevice returns S_OK");
        check(g_guest->get<uint64_t>(kBufB) == device_va, "state block GetDevice returns the device");

        // Record path: Begin, Set, End, then Apply.
        c = make_ctx(device_va);
        d3d::device_begin_state_block(&c);
        check(c.rax == kS_OK, "BeginStateBlock returns S_OK");
        c = make_ctx(device_va);
        c.rdx = 168;  // COLORWRITEENABLE
        c.r8 = 0x5;
        d3d::device_set_render_state(&c);
        c = make_ctx(device_va);
        c.rdx = Guest::va(kBufA);
        d3d::device_end_state_block(&c);
        check(c.rax == kS_OK, "EndStateBlock returns S_OK");
        const uint64_t block_b = g_guest->get<uint64_t>(kBufA);
        check(block_b != 0 && block_b != block_a, "EndStateBlock writes a new block");

        c = make_ctx(device_va);
        c.rdx = 168;
        c.r8 = 0x7;
        d3d::device_set_render_state(&c);
        check(rs_get(168) == 0x7, "render state changed after recording");
        c = make_ctx(device_va);
        c.rcx = block_b;
        check(call_vtable_slot(block_b, 5, c) == kS_OK, "recorded block Apply returns S_OK");
        check(rs_get(168) == 0x5, "Apply restores the value recorded inside Begin/End");

        // Capture on an existing block picks up the current state.
        c = make_ctx(device_va);
        c.rdx = 168;
        c.r8 = 0x9;
        d3d::device_set_render_state(&c);
        c = make_ctx(device_va);
        c.rcx = block_b;
        check(call_vtable_slot(block_b, 4, c) == kS_OK, "state block Capture returns S_OK");
        c = make_ctx(device_va);
        c.rdx = 168;
        c.r8 = 0x3;
        d3d::device_set_render_state(&c);
        c = make_ctx(device_va);
        c.rcx = block_b;
        (void)call_vtable_slot(block_b, 5, c);
        check(rs_get(168) == 0x9, "Capture then Apply restores the captured value");

        // VERTEXSTATE block does not touch pixel state.
        c = make_ctx(device_va);
        c.rdx = 168;
        c.r8 = 0x1;
        d3d::device_set_render_state(&c);
        c = make_ctx(device_va);
        c.rdx = 3;  // D3DSBT_VERTEXSTATE
        c.r8 = Guest::va(kBufA);
        d3d::device_create_state_block(&c);
        const uint64_t block_v = g_guest->get<uint64_t>(kBufA);
        c = make_ctx(device_va);
        c.rdx = 168;
        c.r8 = 0x2;
        d3d::device_set_render_state(&c);
        c = make_ctx(device_va);
        c.rcx = block_v;
        (void)call_vtable_slot(block_v, 5, c);
        check(rs_get(168) == 0x2, "VERTEXSTATE Apply leaves render states alone");

        // Bad type.
        c = make_ctx(device_va);
        c.rdx = 9;
        c.r8 = Guest::va(kBufA);
        d3d::device_create_state_block(&c);
        check(c.rax == kInvalidCall, "CreateStateBlock with a bad type returns INVALIDCALL");
    }

    // ---- 6. two threads hammering the render state ----------------------
    {
        CPUContext c = make_ctx();
        c.rdx = 137;
        c.r8 = 0;
        d3d::device_set_render_state(&c);

        bool in_range = true;
        auto worker = [&](uint64_t buf) {
            for (uint32_t i = 0; i < 2000; ++i) {
                CPUContext w = make_ctx();
                w.rdx = 137;
                w.r8 = i % 3;
                d3d::device_set_render_state(&w);
                CPUContext r = make_ctx();
                r.rdx = 137;
                r.r8 = Guest::va(buf);
                d3d::device_get_render_state(&r);
                const uint32_t v = g_guest->get<uint32_t>(buf);
                if (r.rax != kS_OK || v > 2) in_range = false;
            }
        };
        std::thread t1(worker, kBufA);
        std::thread t2(worker, kBufB);
        t1.join();
        t2.join();
        check(in_range, "two threads: every GetRenderState returns a value that was set");
        check(rs_get(137) <= 2, "two threads: final render state is still valid");
    }

    // ---- 7. the stall-dump counter function still runs ------------------
    {
        outlast_dump_d3d_state_calls();
        check(true, "outlast_dump_d3d_state_calls() runs");
    }

    std::printf("%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
