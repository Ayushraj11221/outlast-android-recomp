#pragma once

// Stateful IDirect3DDevice9 layer.
//
// Every handler has the signature void(CPUContext*) noexcept and receives the
// guest registers directly (Win64 ABI):
//   rcx = this, rdx = arg1, r8 = arg2, r9 = arg3,
//   arg4 at [rsp+0x28], arg5 at [rsp+0x30], arg6 at [rsp+0x38].
// The return address sits at [rsp]; the thunk that the vtable dispatch calls
// pops it after the handler returns.
//
// The storage lives in shims/d3d9_state.cpp. graphics_vulkan_shim.cpp
// registers these handlers into the device vtable with com_method<&fn>().

#include "../runtime/cpu_context.h"

#include <cstdint>

namespace outlast::shims::d3d9 {

// Thunk that pops the guest return address, same shape as com_method in the
// graphics shim. Used for the state block objects' own vtable.
template <LiftedFunc Fn>
void state_thunk(CPUContext* ctx) noexcept {
    Fn(ctx);
    ctx->rsp += 8;
}

template <LiftedFunc Fn>
uint64_t state_method() noexcept {
    const uint64_t va = reinterpret_cast<uint64_t>(&state_thunk<Fn>);
    register_lifted_func(va, &state_thunk<Fn>);
    return va;
}

// ---- IDirect3DDevice9 slots, in vtable order ------------------------------
void device_test_cooperative_level(CPUContext* ctx) noexcept;      // 3
void device_get_available_texture_mem(CPUContext* ctx) noexcept;   // 4
void device_evict_managed_resources(CPUContext* ctx) noexcept;     // 5
void device_get_display_mode(CPUContext* ctx) noexcept;            // 8
void device_set_cursor_properties(CPUContext* ctx) noexcept;       // 10
void device_set_cursor_position(CPUContext* ctx) noexcept;         // 11
void device_show_cursor(CPUContext* ctx) noexcept;                 // 12
void device_set_dialog_box_mode(CPUContext* ctx) noexcept;         // 20
void device_set_transform(CPUContext* ctx) noexcept;               // 44
void device_get_transform(CPUContext* ctx) noexcept;               // 45
void device_multiply_transform(CPUContext* ctx) noexcept;          // 46
void device_set_viewport(CPUContext* ctx) noexcept;                // 47
void device_get_viewport(CPUContext* ctx) noexcept;                // 48
void device_set_material(CPUContext* ctx) noexcept;                // 49
void device_get_material(CPUContext* ctx) noexcept;                // 50
void device_set_light(CPUContext* ctx) noexcept;                   // 51
void device_get_light(CPUContext* ctx) noexcept;                   // 52
void device_light_enable(CPUContext* ctx) noexcept;                // 53
void device_get_light_enable(CPUContext* ctx) noexcept;            // 54
void device_set_clip_plane(CPUContext* ctx) noexcept;              // 55
void device_get_clip_plane(CPUContext* ctx) noexcept;              // 56
void device_set_render_state(CPUContext* ctx) noexcept;            // 57
void device_get_render_state(CPUContext* ctx) noexcept;            // 58
void device_create_state_block(CPUContext* ctx) noexcept;          // 59
void device_begin_state_block(CPUContext* ctx) noexcept;           // 60
void device_end_state_block(CPUContext* ctx) noexcept;             // 61
void device_set_clip_status(CPUContext* ctx) noexcept;             // 62
void device_get_clip_status(CPUContext* ctx) noexcept;             // 63
void device_get_texture(CPUContext* ctx) noexcept;                 // 64
void device_set_texture(CPUContext* ctx) noexcept;                 // 65
void device_get_texture_stage_state(CPUContext* ctx) noexcept;     // 66
void device_set_texture_stage_state(CPUContext* ctx) noexcept;     // 67
void device_get_sampler_state(CPUContext* ctx) noexcept;           // 68
void device_set_sampler_state(CPUContext* ctx) noexcept;           // 69
void device_validate_device(CPUContext* ctx) noexcept;             // 70
void device_set_scissor_rect(CPUContext* ctx) noexcept;            // 75
void device_get_scissor_rect(CPUContext* ctx) noexcept;            // 76
void device_set_software_vertex_processing(CPUContext* ctx) noexcept;  // 77
void device_get_software_vertex_processing(CPUContext* ctx) noexcept;  // 78
void device_set_npatch_mode(CPUContext* ctx) noexcept;             // 79
void device_get_npatch_mode(CPUContext* ctx) noexcept;             // 80
void device_set_vertex_declaration(CPUContext* ctx) noexcept;      // 87
void device_get_vertex_declaration(CPUContext* ctx) noexcept;      // 88
void device_set_fvf(CPUContext* ctx) noexcept;                     // 89
void device_get_fvf(CPUContext* ctx) noexcept;                     // 90
void device_set_vertex_shader(CPUContext* ctx) noexcept;           // 92
void device_get_vertex_shader(CPUContext* ctx) noexcept;           // 93
void device_set_vertex_shader_constant_f(CPUContext* ctx) noexcept;  // 94
void device_get_vertex_shader_constant_f(CPUContext* ctx) noexcept;  // 95
void device_set_vertex_shader_constant_i(CPUContext* ctx) noexcept;  // 96
void device_get_vertex_shader_constant_i(CPUContext* ctx) noexcept;  // 97
void device_set_vertex_shader_constant_b(CPUContext* ctx) noexcept;  // 98
void device_get_vertex_shader_constant_b(CPUContext* ctx) noexcept;  // 99
void device_set_stream_source(CPUContext* ctx) noexcept;           // 100
void device_get_stream_source(CPUContext* ctx) noexcept;           // 101
void device_set_stream_source_freq(CPUContext* ctx) noexcept;      // 102
void device_get_stream_source_freq(CPUContext* ctx) noexcept;      // 103
void device_set_indices(CPUContext* ctx) noexcept;                 // 104
void device_get_indices(CPUContext* ctx) noexcept;                 // 105
void device_set_pixel_shader(CPUContext* ctx) noexcept;            // 107
void device_get_pixel_shader(CPUContext* ctx) noexcept;            // 108
void device_set_pixel_shader_constant_f(CPUContext* ctx) noexcept;  // 109
void device_get_pixel_shader_constant_f(CPUContext* ctx) noexcept;  // 110
void device_set_pixel_shader_constant_i(CPUContext* ctx) noexcept;  // 111
void device_get_pixel_shader_constant_i(CPUContext* ctx) noexcept;  // 112
void device_set_pixel_shader_constant_b(CPUContext* ctx) noexcept;  // 113
void device_get_pixel_shader_constant_b(CPUContext* ctx) noexcept;  // 114

// ---- read-only snapshot for the draw recorder -----------------------------
// The draw recorder needs a consistent copy of the device state at draw time.
// This struct holds only the fields a draw depends on, so one short copy is
// enough and the caller never holds the state mutex.

constexpr uint32_t kDrawSnapshotStreams = 16;
constexpr uint32_t kDrawSnapshotTextures = 16;

struct DrawStreamState {
    uint64_t buffer = 0;
    uint32_t offset = 0;
    uint32_t stride = 0;
};

struct DrawDeviceState {
    uint64_t vertex_declaration = 0;
    uint64_t vertex_shader = 0;
    uint64_t pixel_shader = 0;
    uint64_t index_buffer = 0;
    uint32_t fvf = 0;
    uint64_t textures[kDrawSnapshotTextures]{};
    DrawStreamState streams[kDrawSnapshotStreams]{};
    // Sampler states for samplers 0..15: address U/V/W, mag/min/mip filter,
    // max anisotropy.
    uint32_t sampler[kDrawSnapshotTextures][8]{};
    // Render states, named after their D3DRS_ constants.
    uint32_t zenable = 0;
    uint32_t zwrite_enable = 0;
    uint32_t zfunc = 0;
    uint32_t cull_mode = 0;
    uint32_t alpha_blend_enable = 0;
    uint32_t src_blend = 0;
    uint32_t dest_blend = 0;
    uint32_t blend_op = 0;
    uint32_t alpha_test_enable = 0;
    uint32_t alpha_ref = 0;
    uint32_t alpha_func = 0;
    uint32_t color_write_enable = 0;
    uint32_t fill_mode = 0;
    uint32_t srgb_write_enable = 0;
    uint32_t stencil_enable = 0;
    uint32_t stencil_fail = 0;
    uint32_t stencil_zfail = 0;
    uint32_t stencil_pass = 0;
    uint32_t stencil_func = 0;
    uint32_t stencil_ref = 0;
    uint32_t stencil_mask = 0;
    uint32_t stencil_write_mask = 0;
    uint32_t scissor_test_enable = 0;
    uint32_t two_sided_stencil = 0;
    uint32_t ccw_stencil_fail = 0, ccw_stencil_zfail = 0, ccw_stencil_pass = 0, ccw_stencil_func = 0;
    uint32_t separate_alpha_enable = 0, src_blend_alpha = 0, dest_blend_alpha = 0, blend_op_alpha = 0;
    uint32_t depth_bias = 0, slope_scale_bias = 0;  // float bit patterns
    uint32_t stream_freq[kDrawSnapshotStreams]{};
    uint64_t vs_textures[4]{};   // samplers 257..260
    uint32_t vs_sampler[4][8]{};
    uint32_t viewport[4]{};  // X, Y, Width, Height
    float viewport_min_z = 0.0f;
    float viewport_max_z = 1.0f;
    int32_t scissor[4]{};  // RECT
    // Bumped by every shader-constant Set* call (and by state block Apply), so
    // the recorder can tell whether the constants changed since the last draw
    // without copying 8 KB of registers.
    uint64_t vs_const_generation = 0;
    uint64_t ps_const_generation = 0;
};

// Copies the draw-relevant device state and writes every member of `out`, so the
// caller does not have to zero the struct. Returns false only when `out` is
// null (the same as a plain zeroed snapshot).
bool device_draw_state(DrawDeviceState* out) noexcept;

// Copies the current shader constants. `float_count` vec4s are copied (clamped to the
// register file size); `i_out` receives 16 int4, `b_out` 16 bools. Any pointer may be null.
void device_copy_constants(bool pixel, uint32_t float_count, float* f_out, int32_t* i_out,
                           uint32_t* b_out) noexcept;

// Resets viewport and scissor to (0, 0, width, height, 0.0f, 1.0f), as D3D9 does on SetRenderTarget(0, rt).
void device_reset_viewport(uint32_t width, uint32_t height) noexcept;

// ---- IDirect3DStateBlock9 methods ----------------------------------------
void state_block_get_device(CPUContext* ctx) noexcept;  // 3
void state_block_capture(CPUContext* ctx) noexcept;     // 4
void state_block_apply(CPUContext* ctx) noexcept;       // 5

}  // namespace outlast::shims::d3d9
