#pragma once

// Real Direct3D9 resource objects (textures, surfaces, buffers, shaders and
// vertex declarations) backed by host memory.
//
// In this project guest memory above the PE image is host memory, so a host
// buffer address can be handed to the guest as a guest pointer. `Lock` therefore
// returns a pointer into a real buffer, and `Unlock` only clears a flag.
//
// Handlers have the usual shim shape: void fn(CPUContext*) noexcept, called with
// the guest registers (Win64 ABI): rcx = this, rdx/r8/r9 = args 1..3, arg4 at
// [rsp+0x28], arg5 at [rsp+0x30], arg6 at [rsp+0x38], arg7 at [rsp+0x40].
// The thunk pops the guest return address after the handler returns.

#include "../runtime/cpu_context.h"

#include <cstddef>
#include <cstdint>

namespace outlast::shims::d3d9res {

// Same shape as state_thunk in d3d9_state.h: pops the guest return address.
template <LiftedFunc Fn>
void res_thunk(CPUContext* ctx) noexcept {
    Fn(ctx);
    ctx->rsp += 8;
}

template <LiftedFunc Fn>
uint64_t res_method() noexcept {
    const uint64_t va = reinterpret_cast<uint64_t>(&res_thunk<Fn>);
    register_lifted_func(va, &res_thunk<Fn>);
    return va;
}

// ---- IDirect3DDevice9 slots, in vtable order -------------------------------
void create_texture(CPUContext* ctx) noexcept;                  // 23
void create_volume_texture(CPUContext* ctx) noexcept;           // 24
void create_cube_texture(CPUContext* ctx) noexcept;             // 25
void create_vertex_buffer(CPUContext* ctx) noexcept;            // 26
void create_index_buffer(CPUContext* ctx) noexcept;             // 27
void create_render_target(CPUContext* ctx) noexcept;            // 28
void create_depth_stencil_surface(CPUContext* ctx) noexcept;    // 29
void update_surface(CPUContext* ctx) noexcept;                  // 30
void update_texture(CPUContext* ctx) noexcept;                  // 31
void get_render_target_data(CPUContext* ctx) noexcept;          // 32
void stretch_rect(CPUContext* ctx) noexcept;                    // 34
void color_fill(CPUContext* ctx) noexcept;                      // 35
void create_offscreen_plain_surface(CPUContext* ctx) noexcept;  // 36
void set_render_target(CPUContext* ctx) noexcept;               // 37
void get_render_target(CPUContext* ctx) noexcept;               // 38
void set_depth_stencil_surface(CPUContext* ctx) noexcept;       // 39
void get_depth_stencil_surface(CPUContext* ctx) noexcept;       // 40
void create_vertex_declaration(CPUContext* ctx) noexcept;       // 86
void create_vertex_shader(CPUContext* ctx) noexcept;            // 91
void create_pixel_shader(CPUContext* ctx) noexcept;             // 106

// ---- Renderer accessor API -------------------------------------------------
// The renderer looks a resource up by the pointer the guest holds. Lookup is a
// registry hit, so an unknown pointer is safe (returns false).
//
// Resource kinds: the D3DRESOURCETYPE value where one exists, plus 8/9/10 for
// the non-resource objects.
enum class Kind : uint32_t {
    Surface = 1,
    Volume = 2,
    Texture = 3,
    VolumeTexture = 4,
    CubeTexture = 5,
    VertexBuffer = 6,
    IndexBuffer = 7,
    VertexDeclaration = 8,
    VertexShader = 9,
    PixelShader = 10,
};

struct FormatInfo {
    uint32_t bytes_per_block = 4;  // bytes per pixel, or per 4x4 block for DXT
    uint32_t block_w = 1;
    uint32_t block_h = 1;
};

FormatInfo format_info(uint32_t format) noexcept;

struct ResourceView {
    Kind kind = Kind::Surface;
    uint32_t format = 0;
    uint32_t usage = 0;
    uint32_t pool = 0;
    uint32_t fvf = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t depth = 0;
    uint32_t levels = 0;
    uint32_t faces = 0;
    uint32_t block_bytes = 0;
    uint32_t block_w = 1;
    uint32_t block_h = 1;
    uint64_t size_bytes = 0;       // bytes of this object (level 0 face 0 first)
    uint32_t dirty_generation = 0;
    uint32_t cpu_generation = 0;
    uint64_t container = 0;        // owning texture pointer, 0 if standalone
    uint64_t device = 0;
    const uint8_t* data = nullptr;  // level 0, face 0
    const uint8_t* code = nullptr;  // shader bytecode or declaration elements
    uint64_t code_size = 0;
    uint64_t code_hash = 0;         // FNV-1a 64 over the bytes
    uint32_t shader_version = 0;
    uint64_t element_count = 0;     // vertex declaration entries, incl. terminator
};

// Returns false when the pointer is not one of our live objects.
bool lookup(uint64_t object_va, ResourceView* out) noexcept;

// GPU readback hook installed by the Vulkan renderer. It copies the GPU image of
// `resource_va` into `dst` (dst_w x dst_h, dst_pitch bytes per row), converted to
// D3D format `dst_format`. Returns false when no GPU image exists for the resource.
using ReadbackFn = bool (*)(uint64_t resource_va, void* dst, uint32_t dst_w, uint32_t dst_h,
                            uint32_t dst_pitch, uint32_t dst_format) noexcept;
void set_readback_hook(ReadbackFn fn) noexcept;

uint32_t level_pitch(uint64_t object_va, uint32_t face, uint32_t level) noexcept;
uint64_t level_size(uint64_t object_va, uint32_t face, uint32_t level) noexcept;
const uint8_t* level_data(uint64_t object_va, uint32_t face, uint32_t level) noexcept;
uint32_t dirty_generation(uint64_t object_va) noexcept;

// Current render target (index 0..3; the default one when nothing was set) and
// current depth-stencil surface. Read-only and never changes a ref count, so a
// reader can store the pointer without keeping the object alive.
uint64_t current_render_target(uint32_t index) noexcept;
uint64_t current_depth_stencil() noexcept;

// Returns a registered backbuffer surface (render-target usage, D3D format
// `format`, `width` x `height`). Swapchain and device GetBackBuffer use this so
// the recorder and the renderer can look the surface up like any other resource.
uint64_t get_or_create_backbuffer(uint32_t width, uint32_t height, uint32_t format) noexcept;

}  // namespace outlast::shims::d3d9res
