#pragma once

// D3D9 draw recorder.
//
// The game calls IDirect3DDevice9::Draw* about 10k times per second and about
// 1.4M times per session (slot 82 alone). Every draw is still a no-op. This
// module records what each draw would need: the pipeline state, the shaders,
// the vertex declaration, buffers, textures and the render target. A future
// renderer can replay the recording.
//
// Recording is cheap: no allocation per draw except the UP data copy, no log
// line per draw, and one short lock. The frame is closed by Present.
//
// Handlers have the usual shim shape: void fn(CPUContext*) noexcept, called with
// the guest registers (Win64 ABI): rcx = this, rdx/r8/r9 = args 1..3, arg4 at
// [rsp+0x28], arg5 at [rsp+0x30], ... The thunk pops the guest return address.
//
// Threading: draws, Clear and Present must come from the same thread (the game
// uses one render thread). `recorder_peek_last_frame()` returns a pointer that
// stays valid until the frame is dropped from the finished queue or handed to a
// consumer; it is never the frame that is being recorded. Use
// recorder_pop_frame()/recorder_release_frame() to consume frames safely.

#include "../runtime/cpu_context.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace outlast::shims::d3d9rec {

// Same shape as state_thunk in d3d9_state.h: pops the guest return address.
template <LiftedFunc Fn>
void rec_thunk(CPUContext* ctx) noexcept {
    Fn(ctx);
    ctx->rsp += 8;
}

template <LiftedFunc Fn>
uint64_t rec_method() noexcept {
    const uint64_t va = reinterpret_cast<uint64_t>(&rec_thunk<Fn>);
    register_lifted_func(va, &rec_thunk<Fn>);
    return va;
}

// ---- limits ---------------------------------------------------------------
constexpr uint32_t kMaxStreams = 16;
constexpr uint32_t kMaxSamplers = 16;
constexpr uint32_t kMaxDrawsPerFrame = 20000;  // ~37 MB worst case at 1848 B/record (phone RAM)
constexpr size_t kArenaCapBytes = 16u * 1024u * 1024u;
constexpr uint32_t kClearRectMax = 4;

// ---- records --------------------------------------------------------------
enum class DrawKind : uint32_t {
    Primitive = 0,           // slot 81
    IndexedPrimitive = 1,    // slot 82
    PrimitiveUp = 2,         // slot 83
    IndexedPrimitiveUp = 3,  // slot 84
};

enum DrawFlag : uint32_t {
    kDrawUsesUP = 1u,        // data came from a stream-zero pointer
    kDrawUPDropped = 2u,     // the arena was full, so the UP data was not copied
};

enum FrameFlag : uint32_t {
    kFrameDroppedDraws = 1u,   // draws per frame exceeded kMaxDrawsPerFrame
    kFrameArenaOverflow = 2u,  // UP data did not fit in the 16 MiB arena
};

struct VertexStreamRecord {
    uint64_t buffer = 0;
    uint32_t offset = 0;
    uint32_t stride = 0;
    uint32_t size_bytes = 0;
    uint32_t generation = 0;
    uint32_t valid = 0;  // 1 when the buffer is a live resource
};

struct TextureRecord {
    uint64_t texture = 0;
    uint32_t format = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t levels = 0;
    uint32_t generation = 0;
    uint32_t valid = 0;
};

struct SamplerRecord {
    uint32_t address_u = 0;
    uint32_t address_v = 0;
    uint32_t address_w = 0;
    uint32_t mag_filter = 0;
    uint32_t min_filter = 0;
    uint32_t mip_filter = 0;
    uint32_t max_anisotropy = 0;
    uint32_t srgb = 0;
};

// The render states a draw depends on. Values are the raw D3DRS_ values.
struct RenderStateRecord {
    uint32_t zenable = 0;
    uint32_t z_write_enable = 0;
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
    uint32_t depth_bias = 0, slope_scale_bias = 0;
};

struct DrawRecord {
    uint64_t sequence = 0;  // index inside the frame
    uint32_t kind = 0;      // DrawKind
    uint32_t primitive_type = 0;
    uint32_t primitive_count = 0;
    uint32_t start_vertex = 0;  // slot 81
    uint32_t base_vertex = 0;   // slot 82
    uint32_t min_vertex = 0;
    uint32_t num_vertices = 0;
    uint32_t start_index = 0;
    uint32_t index_format = 0;  // slot 84 IndexDataFormat
    uint32_t flags = 0;         // DrawFlag

    // Shaders. The pointers are guest pointers and are only hints: a shader can
    // be released after the draw, so the hash (FNV-1a 64 of the bytecode) is the
    // stable identity.
    uint64_t vertex_shader = 0;
    uint64_t vertex_shader_hash = 0;
    uint32_t vertex_shader_version = 0;
    uint32_t vertex_declaration_elements = 0;
    uint64_t pixel_shader = 0;
    uint64_t pixel_shader_hash = 0;
    uint32_t pixel_shader_version = 0;
    uint32_t decl_valid = 0;
    uint64_t vertex_declaration = 0;
    uint64_t vertex_declaration_hash = 0;
    uint32_t fvf = 0;
    // Shader constant generations: equal values mean the constants did not
    // change between two draws.
    uint64_t vs_const_generation = 0;
    uint64_t ps_const_generation = 0;

    uint32_t stream_count = 0;
    VertexStreamRecord streams[kMaxStreams];

    uint64_t index_buffer = 0;
    uint32_t index_buffer_format = 0;
    uint32_t index_buffer_generation = 0;
    uint32_t index_buffer_valid = 0;

    uint32_t bound_samplers = 0;  // bitmask of samplers with a non-null texture
    TextureRecord textures[kMaxSamplers];
    SamplerRecord samplers[kMaxSamplers];
    uint32_t stream_freq[kMaxStreams] = {};
    uint64_t vs_textures[4] = {};
    SamplerRecord vs_samplers[4];

    uint64_t render_target = 0;
    uint32_t render_target_valid = 0;
    uint32_t rt_width = 0;
    uint32_t rt_height = 0;
    uint32_t rt_format = 0;
    uint64_t depth_surface = 0;
    uint32_t depth_valid = 0;
    uint32_t depth_width = 0;
    uint32_t depth_height = 0;

    uint32_t viewport_x = 0;
    uint32_t viewport_y = 0;
    uint32_t viewport_width = 0;
    uint32_t viewport_height = 0;
    float viewport_min_z = 0.0f;
    float viewport_max_z = 1.0f;
    int32_t scissor[4] = {0, 0, 0, 0};

    RenderStateRecord rs;

    // UP data, copied into FrameRecording::arena.
    uint64_t up_vertex_offset = 0;
    uint32_t up_vertex_bytes = 0;
    uint64_t up_index_offset = 0;
    uint32_t up_index_bytes = 0;
    uint32_t up_stride = 0;  // vertex stride passed to the *UP draw
};

struct ClearRecord {
    uint32_t flags = 0;  // D3DCLEAR_* bits
    uint32_t color = 0;
    float z = 0.0f;
    uint32_t stencil = 0;
    uint32_t rect_count = 0;
    int32_t rects[kClearRectMax][4] = {};
};

struct FrameRecording {
    std::vector<DrawRecord> draws;
    std::vector<ClearRecord> clears;
    std::vector<uint8_t> arena;  // UP data, referenced by the draw offsets
    uint64_t frame_index = 0;
    uint32_t flags = 0;  // FrameFlag
    uint32_t dropped_draws = 0;
    uint32_t dropped_arena_bytes = 0;
};

struct RecorderStats {
    uint64_t draws[5] = {};  // 0..3 = draw kinds, 4 = ProcessVertices
    uint64_t clears = 0;
    uint64_t presents = 0;
    uint64_t frames_dropped = 0;   // oldest frame dropped from the queue
    uint64_t frames_consumed = 0;  // frames popped by the consumer
    uint64_t dropped_draws = 0;    // draws not stored: over the per-frame cap, or no free frame slot
    uint64_t arena_overflow_bytes = 0;
};

// Optional immediate-mode consumers (the Vulkan renderer). Called on the game's render
// thread right as the draw / clear happens, before it is stored. Null = recording only.
using DrawHook = void (*)(const DrawRecord& rec, const uint8_t* up_vertex, uint64_t up_vertex_bytes,
                          const uint8_t* up_index, uint64_t up_index_bytes);
using ClearHook = void (*)(const ClearRecord& rec);
void recorder_set_hooks(DrawHook draw, ClearHook clear) noexcept;

// ---- IDirect3DDevice9 handlers (slots 81..85) ------------------------------
void draw_primitive(CPUContext* ctx) noexcept;             // 81
void draw_indexed_primitive(CPUContext* ctx) noexcept;     // 82
void draw_primitive_up(CPUContext* ctx) noexcept;          // 83
void draw_indexed_primitive_up(CPUContext* ctx) noexcept;  // 84
void process_vertices(CPUContext* ctx) noexcept;           // 85

// ---- hooks called by the existing Clear (43) and Present (17) handlers -----
void notify_clear(CPUContext* ctx) noexcept;
void notify_present() noexcept;

// ---- frame API ------------------------------------------------------------
// The frame that is being recorded is not visible. A finished frame goes to a
// queue of at most 3. When the queue is full the oldest frame is dropped.
FrameRecording* recorder_peek_last_frame() noexcept;
FrameRecording* recorder_pop_frame() noexcept;          // nullptr when empty
void recorder_release_frame(FrameRecording* frame) noexcept;

// Drops the current frame without publishing it. For tests and Reset.
void recorder_reset() noexcept;

// Test only: lowers the per-frame limits so a host test can reach them without
// 200000 draws. The shipping build never calls it; defaults are kMaxDrawsPerFrame
// and kArenaCapBytes.
void recorder_set_frame_limits_for_test(uint32_t max_draws, size_t arena_bytes) noexcept;

RecorderStats recorder_stats() noexcept;

// One compact summary line for the diagnostics. Pure function of the frame, so
// the host test can check it.
std::string build_frame_summary(const FrameRecording& frame) noexcept;

}  // namespace outlast::shims::d3d9rec
