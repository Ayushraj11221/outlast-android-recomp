// D3D9 draw recorder: captures one record per draw and one per Clear, and
// publishes a frame at Present.
//
// The hot path must stay cheap. Per draw: copy the draw state (one short lock in
// d3d9_state), look up the objects the draw uses (registry hits), build the
// record on the stack, then take this module's lock once to append it. No log
// line, no allocation except the arena bytes of a UP draw.
//
// Nothing here calls into the guest or into a graphics backend.

#include "d3d9_recorder.h"

#include "d3d9_resources.h"
#include "d3d9_state.h"
#include "shim_registry.h"

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <sys/stat.h>
#include <unistd.h>

namespace outlast::shims::d3d9rec {
namespace {

constexpr uint64_t kS_OK = 0;

// UP data: a single draw larger than this is treated as a bad call and its data
// is dropped instead of copied.
constexpr uint64_t kMaxUPCopyBytes = 4u * 1024u * 1024u;

// Byte count of `count` elements of `element_size` bytes, without overflow. A
// value above kMaxUPCopyBytes means "too big": commit() then drops the data.
uint64_t copy_bytes(uint64_t count, uint32_t element_size) noexcept {
    if (count == 0 || element_size == 0) {
        return 0;
    }
    if (count > (kMaxUPCopyBytes + 1) / element_size) {
        return kMaxUPCopyBytes + 1;
    }
    return count * element_size;
}

// Per-frame limits. They are variables only so the host test can lower them;
// the shipping code never changes them.
std::atomic<uint32_t> g_max_draws_per_frame{kMaxDrawsPerFrame};
std::atomic<size_t> g_arena_cap_bytes{kArenaCapBytes};

// A frame queue of 3 plus the frame being recorded.
constexpr uint32_t kPoolSize = 4;
constexpr uint32_t kQueueMax = 3;
constexpr uint32_t kNone = kPoolSize;

constexpr uint32_t kDiagEveryPresents = 300;
constexpr uint32_t kMaxShaderLines = 4000;
constexpr uint32_t kMaxDeclLines = 4000;

// ---- guest argument helpers ----------------------------------------------
// Win64: rcx = this, rdx/r8/r9 = args 1..3, arg4 at [rsp+0x28], ...
uint64_t stack_arg(CPUContext* ctx, uint32_t index) noexcept {
    if (ctx->rsp == 0) {
        return 0;
    }
    return mem_read<uint64_t>(ctx->rsp + 0x28 + 8ULL * index);
}

// ---- geometry helpers -----------------------------------------------------
enum : uint32_t {
    kPtPointList = 1,
    kPtLineList = 2,
    kPtLineStrip = 3,
    kPtTriangleList = 4,
    kPtTriangleStrip = 5,
    kPtTriangleFan = 6,
};

uint64_t vertex_count_for(uint32_t prim_type, uint32_t prim_count) noexcept {
    switch (prim_type) {
        case kPtPointList: return prim_count;
        case kPtLineList: return 2ULL * prim_count;
        case kPtLineStrip: return static_cast<uint64_t>(prim_count) + 1ULL;
        case kPtTriangleList: return 3ULL * prim_count;
        case kPtTriangleStrip:
        case kPtTriangleFan: return static_cast<uint64_t>(prim_count) + 2ULL;
        default: return 0;
    }
}

uint64_t index_count_for(uint32_t prim_type, uint32_t prim_count) noexcept {
    // The index count per primitive equals the vertex count of one primitive.
    return vertex_count_for(prim_type, prim_count);
}

// ---- counters -------------------------------------------------------------
std::atomic<uint64_t> g_draws[5];
std::atomic<uint64_t> g_clears{0};
std::atomic<uint64_t> g_presents{0};
std::atomic<uint64_t> g_frames_dropped{0};
std::atomic<uint64_t> g_frames_consumed{0};
std::atomic<uint64_t> g_dropped_draws{0};
std::atomic<uint64_t> g_arena_overflow_bytes{0};

// ---- frame pool -----------------------------------------------------------
// g_lock protects: frames[], used[], queue, current, next_frame_index and
// g_last (stored under the lock, read with acquire).
struct RecorderState {
    std::mutex lock;
    FrameRecording frames[kPoolSize];
    bool used[kPoolSize] = {};
    std::deque<uint32_t> queue;
    uint32_t current = kNone;
    uint64_t next_frame_index = 0;
};

RecorderState& rec_state() noexcept {
    static RecorderState state;
    return state;
}

std::atomic<FrameRecording*> g_last{nullptr};

void reset_frame(FrameRecording& f) noexcept {
    f.draws.clear();
    f.clears.clear();
    f.arena.clear();
    f.flags = 0;
    f.dropped_draws = 0;
    f.dropped_arena_bytes = 0;
}

// Picks a free pool slot and starts a new frame in it. Caller holds the lock.
void start_frame_locked(RecorderState& r) noexcept {
    if (r.current != kNone) {
        return;
    }
    for (uint32_t i = 0; i < kPoolSize; ++i) {
        if (!r.used[i]) {
            reset_frame(r.frames[i]);
            r.frames[i].frame_index = r.next_frame_index++;
            r.used[i] = true;
            r.current = i;
            return;
        }
    }
    // All four slots are in use: three queued and one being recorded, so this
    // cannot happen. Keep the recorder alive if it does.
}

FrameRecording* current_or_new_locked(RecorderState& r) noexcept {
    if (r.current == kNone) {
        start_frame_locked(r);
    }
    if (r.current == kNone) {
        return nullptr;
    }
    return &r.frames[r.current];
}

// ---- record building ------------------------------------------------------
void fill_shader(uint64_t shader_va, uint64_t* out_ptr, uint64_t* out_hash, uint32_t* out_version) noexcept {
    *out_ptr = shader_va;
    *out_hash = 0;
    *out_version = 0;
    if (shader_va == 0) {
        return;
    }
    d3d9res::ResourceView v{};
    if (d3d9res::lookup(shader_va, &v)) {
        *out_hash = v.code_hash;
        *out_version = v.shader_version;
    }
}

void fill_from_state(DrawRecord* rec) noexcept {
    // device_draw_state() writes every member, so the struct needs no zeroing.
    d3d9::DrawDeviceState st;
    if (!d3d9::device_draw_state(&st)) {
        return;
    }

    fill_shader(st.vertex_shader, &rec->vertex_shader, &rec->vertex_shader_hash,
                &rec->vertex_shader_version);
    fill_shader(st.pixel_shader, &rec->pixel_shader, &rec->pixel_shader_hash,
                &rec->pixel_shader_version);

    rec->vertex_declaration = st.vertex_declaration;
    rec->fvf = st.fvf;
    if (st.vertex_declaration != 0) {
        d3d9res::ResourceView v{};
        if (d3d9res::lookup(st.vertex_declaration, &v)) {
            rec->vertex_declaration_hash = v.code_hash;
            rec->vertex_declaration_elements = static_cast<uint32_t>(v.element_count);
            rec->decl_valid = 1;
        }
    }

    rec->vs_const_generation = st.vs_const_generation;
    rec->ps_const_generation = st.ps_const_generation;

    for (uint32_t i = 0; i < kMaxStreams; ++i) {
        const uint64_t buffer = st.streams[i].buffer;
        if (buffer == 0) {
            continue;
        }
        VertexStreamRecord& out = rec->streams[i];
        out.buffer = buffer;
        out.offset = st.streams[i].offset;
        out.stride = st.streams[i].stride;
        d3d9res::ResourceView v{};
        if (d3d9res::lookup(buffer, &v)) {
            out.valid = 1;
            out.size_bytes = static_cast<uint32_t>(
                (v.size_bytes > 0xFFFFFFFFULL) ? 0xFFFFFFFFULL : v.size_bytes);
            out.generation = v.dirty_generation;
        }
        ++rec->stream_count;
    }

    rec->index_buffer = st.index_buffer;
    if (st.index_buffer != 0) {
        d3d9res::ResourceView v{};
        if (d3d9res::lookup(st.index_buffer, &v)) {
            rec->index_buffer_valid = 1;
            rec->index_buffer_format = v.format;
            rec->index_buffer_generation = v.dirty_generation;
        }
    }

    for (uint32_t i = 0; i < kMaxSamplers; ++i) {
        SamplerRecord& s = rec->samplers[i];
        s.address_u = st.sampler[i][0];
        s.address_v = st.sampler[i][1];
        s.address_w = st.sampler[i][2];
        s.mag_filter = st.sampler[i][3];
        s.min_filter = st.sampler[i][4];
        s.mip_filter = st.sampler[i][5];
        s.max_anisotropy = st.sampler[i][6];
        s.srgb = st.sampler[i][7];

        const uint64_t texture = st.textures[i];
        if (texture == 0) {
            continue;
        }
        rec->bound_samplers |= (1u << i);
        TextureRecord& t = rec->textures[i];
        t.texture = texture;
        d3d9res::ResourceView v{};
        if (d3d9res::lookup(texture, &v)) {
            t.valid = 1;
            t.format = v.format;
            t.width = v.width;
            t.height = v.height;
            t.levels = v.levels;
            t.generation = v.dirty_generation;
        }
    }

    rec->render_target = d3d9res::current_render_target(0);
    if (rec->render_target != 0) {
        d3d9res::ResourceView v{};
        if (d3d9res::lookup(rec->render_target, &v)) {
            rec->render_target_valid = 1;
            rec->rt_width = v.width;
            rec->rt_height = v.height;
            rec->rt_format = v.format;
        }
    }
    rec->depth_surface = d3d9res::current_depth_stencil();
    if (rec->depth_surface != 0) {
        d3d9res::ResourceView v{};
        if (d3d9res::lookup(rec->depth_surface, &v)) {
            rec->depth_valid = 1;
            rec->depth_width = v.width;
            rec->depth_height = v.height;
        }
    }

    rec->viewport_x = st.viewport[0];
    rec->viewport_y = st.viewport[1];
    rec->viewport_width = st.viewport[2];
    rec->viewport_height = st.viewport[3];
    rec->viewport_min_z = st.viewport_min_z;
    rec->viewport_max_z = st.viewport_max_z;
    for (uint32_t i = 0; i < 4; ++i) {
        rec->scissor[i] = st.scissor[i];
    }

    RenderStateRecord& rs = rec->rs;
    rs.zenable = st.zenable;
    rs.z_write_enable = st.zwrite_enable;
    rs.zfunc = st.zfunc;
    rs.cull_mode = st.cull_mode;
    rs.alpha_blend_enable = st.alpha_blend_enable;
    rs.src_blend = st.src_blend;
    rs.dest_blend = st.dest_blend;
    rs.blend_op = st.blend_op;
    rs.alpha_test_enable = st.alpha_test_enable;
    rs.alpha_ref = st.alpha_ref;
    rs.alpha_func = st.alpha_func;
    rs.color_write_enable = st.color_write_enable;
    rs.fill_mode = st.fill_mode;
    rs.srgb_write_enable = st.srgb_write_enable;
    rs.stencil_enable = st.stencil_enable;
    rs.stencil_fail = st.stencil_fail;
    rs.stencil_zfail = st.stencil_zfail;
    rs.stencil_pass = st.stencil_pass;
    rs.stencil_func = st.stencil_func;
    rs.stencil_ref = st.stencil_ref;
    rs.stencil_mask = st.stencil_mask;
    rs.stencil_write_mask = st.stencil_write_mask;
    rs.scissor_test_enable = st.scissor_test_enable;
    rs.two_sided_stencil = st.two_sided_stencil;
    rs.ccw_stencil_fail = st.ccw_stencil_fail;
    rs.ccw_stencil_zfail = st.ccw_stencil_zfail;
    rs.ccw_stencil_pass = st.ccw_stencil_pass;
    rs.ccw_stencil_func = st.ccw_stencil_func;
    rs.separate_alpha_enable = st.separate_alpha_enable;
    rs.src_blend_alpha = st.src_blend_alpha;
    rs.dest_blend_alpha = st.dest_blend_alpha;
    rs.blend_op_alpha = st.blend_op_alpha;
    rs.depth_bias = st.depth_bias;
    rs.slope_scale_bias = st.slope_scale_bias;
    for (uint32_t i = 0; i < kMaxStreams; ++i) {
        rec->stream_freq[i] = st.stream_freq[i];
    }
    for (uint32_t i = 0; i < 4; ++i) {
        rec->vs_textures[i] = st.vs_textures[i];
        SamplerRecord& s = rec->vs_samplers[i];
        s.address_u = st.vs_sampler[i][0];
        s.address_v = st.vs_sampler[i][1];
        s.address_w = st.vs_sampler[i][2];
        s.mag_filter = st.vs_sampler[i][3];
        s.min_filter = st.vs_sampler[i][4];
        s.mip_filter = st.vs_sampler[i][5];
        s.max_anisotropy = st.vs_sampler[i][6];
        s.srgb = st.vs_sampler[i][7];
    }
}

// Appends the record and, when given, the UP bytes. `vtx`/`idx` are host
// pointers; the caller translates the guest pointers first.
void saturating_add(uint32_t& target, uint64_t value) noexcept {
    const uint64_t sum = static_cast<uint64_t>(target) + value;
    target = static_cast<uint32_t>((sum > 0xFFFFFFFFULL) ? 0xFFFFFFFFULL : sum);
}

std::atomic<DrawHook> g_draw_hook{nullptr};
std::atomic<ClearHook> g_clear_hook{nullptr};

static bool rec_diag_enabled() noexcept {
    static int on = -1;
    if (__builtin_expect(on < 0, 0)) {
        on = (::access("/sdcard/Outlast/diag.txt", F_OK) == 0) ? 1 : 0;
    }
    return on == 1;
}

void commit(DrawRecord* rec, const uint8_t* vtx, uint64_t vtx_bytes, const uint8_t* idx,
            uint64_t idx_bytes) noexcept {
    if (DrawHook hook = g_draw_hook.load(std::memory_order_acquire)) {
        hook(*rec, vtx, vtx_bytes, idx, idx_bytes);
        // When the Vulkan renderer consumes draws synchronously, skip the per-draw
        // mutex lock, DrawRecord copy, and UP arena copy unless diag.txt is enabled.
        if (__builtin_expect(!rec_diag_enabled(), 1)) {
            return;
        }
    }
    RecorderState& r = rec_state();
    std::lock_guard<std::mutex> guard(r.lock);
    FrameRecording* frame = current_or_new_locked(r);
    if (frame == nullptr) {
        // A consumer holds every pool slot, so there is nowhere to record. The
        // draw is counted as dropped rather than silently lost.
        g_dropped_draws.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (frame->draws.size() >= g_max_draws_per_frame.load(std::memory_order_relaxed)) {
        if (frame->dropped_draws == 0) {
            frame->flags |= kFrameDroppedDraws;
        }
        ++frame->dropped_draws;
        g_dropped_draws.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    const uint64_t arena_cap = g_arena_cap_bytes.load(std::memory_order_relaxed);
    if (vtx != nullptr && vtx_bytes != 0) {
        const uint64_t used = frame->arena.size();
        if (vtx_bytes > kMaxUPCopyBytes || used + vtx_bytes > arena_cap) {
            frame->flags |= kFrameArenaOverflow;
            saturating_add(frame->dropped_arena_bytes, vtx_bytes);
            rec->flags |= kDrawUPDropped;
            g_arena_overflow_bytes.fetch_add(vtx_bytes, std::memory_order_relaxed);
        } else {
            rec->up_vertex_offset = used;
            rec->up_vertex_bytes = static_cast<uint32_t>(vtx_bytes);
            frame->arena.insert(frame->arena.end(), vtx, vtx + vtx_bytes);
        }
    }
    if (idx != nullptr && idx_bytes != 0) {
        const uint64_t used = frame->arena.size();
        if (idx_bytes > kMaxUPCopyBytes || used + idx_bytes > arena_cap) {
            frame->flags |= kFrameArenaOverflow;
            saturating_add(frame->dropped_arena_bytes, idx_bytes);
            rec->flags |= kDrawUPDropped;
            g_arena_overflow_bytes.fetch_add(idx_bytes, std::memory_order_relaxed);
        } else {
            rec->up_index_offset = used;
            rec->up_index_bytes = static_cast<uint32_t>(idx_bytes);
            frame->arena.insert(frame->arena.end(), idx, idx + idx_bytes);
        }
    }

    rec->sequence = frame->draws.size();
    frame->draws.push_back(*rec);
}

const uint8_t* guest_ptr(uint64_t va) noexcept {
    return (va == 0) ? nullptr : mem_translate(va);
}

// ---- diagnostics ----------------------------------------------------------
struct DiagState {
    std::mutex lock;
    std::unordered_set<uint64_t> shader_hashes;
    std::unordered_set<uint64_t> decl_hashes;
    uint32_t shader_lines = 0;
    uint32_t decl_lines = 0;
};

DiagState& diag_state() noexcept {
    static DiagState state;
    return state;
}

std::string format_declaration(const d3d9res::ResourceView& v) noexcept {
    std::string out;
    const uint8_t* elems = v.code;
    if (elems == nullptr || v.code_size < 8) {
        out = "elements=0";
        return out;
    }
    const uint64_t count = v.code_size / 8;
    for (uint64_t i = 0; i < count && i < 16; ++i) {
        const uint8_t* e = elems + i * 8;
        uint16_t stream = 0;
        uint16_t offset = 0;
        std::memcpy(&stream, e, 2);
        std::memcpy(&offset, e + 2, 2);
        char item[80];
        std::snprintf(item, sizeof(item), "s%u o%u t%u m%u u%u i%u", static_cast<unsigned>(stream),
                      static_cast<unsigned>(offset), static_cast<unsigned>(e[4]),
                      static_cast<unsigned>(e[5]), static_cast<unsigned>(e[6]),
                      static_cast<unsigned>(e[7]));
        if (!out.empty()) {
            out += "; ";
        }
        out += item;
    }
    if (count > 16) {
        out += "; ...";
    }
    return out;
}

// Runs once per Present, never per draw. Draws usually reuse a handful of
// shaders, so the first pass collects the unique hashes of the frame and the
// second pass takes the diagnostic lock once.
struct ShaderSeen {
    uint64_t hash = 0;
    uint64_t ptr = 0;
    uint32_t version = 0;
    bool vertex = false;
};

void scan_new_resources(const FrameRecording& frame) noexcept {
    if (frame.draws.empty()) {
        return;
    }
    std::vector<ShaderSeen> shaders;
    std::vector<uint64_t> decls;  // hash values, first occurrence only
    std::unordered_set<uint64_t> local_shader;
    std::unordered_set<uint64_t> local_decl;
    for (const DrawRecord& rec : frame.draws) {
        if (rec.vertex_shader_hash != 0 && local_shader.insert(rec.vertex_shader_hash).second) {
            ShaderSeen s;
            s.hash = rec.vertex_shader_hash;
            s.ptr = rec.vertex_shader;
            s.version = rec.vertex_shader_version;
            s.vertex = true;
            shaders.push_back(s);
        }
        if (rec.pixel_shader_hash != 0 && local_shader.insert(rec.pixel_shader_hash).second) {
            ShaderSeen s;
            s.hash = rec.pixel_shader_hash;
            s.ptr = rec.pixel_shader;
            s.version = rec.pixel_shader_version;
            s.vertex = false;
            shaders.push_back(s);
        }
        if (rec.vertex_declaration_hash != 0 &&
            local_decl.insert(rec.vertex_declaration_hash).second) {
            decls.push_back(rec.vertex_declaration_hash);
        }
    }

    DiagState& d = diag_state();
    for (const ShaderSeen& s : shaders) {
        bool is_new = false;
        {
            std::lock_guard<std::mutex> guard(d.lock);
            if (d.shader_lines < kMaxShaderLines && d.shader_hashes.insert(s.hash).second) {
                ++d.shader_lines;
                is_new = true;
            }
        }
        if (!is_new) {
            continue;
        }
        d3d9res::ResourceView v{};
        const uint64_t bytes = d3d9res::lookup(s.ptr, &v) ? v.code_size : 0;
        if (bytes > 0 && v.code != nullptr) {  // dump raw bytecode for offline translator testing
            ::mkdir("/sdcard/Outlast/shaders", 0777);
            char path[128];
            std::snprintf(path, sizeof(path), "/sdcard/Outlast/shaders/%s_%016llx.bin",
                          s.vertex ? "vs" : "ps", static_cast<unsigned long long>(s.hash));
            if (FILE* f = std::fopen(path, "wb")) {
                std::fwrite(v.code, 1, static_cast<size_t>(bytes), f);
                std::fclose(f);
            }
        }
        char buf[176];
        std::snprintf(buf, sizeof(buf), "%s hash=%016llx version=%08x bytes=%llu first_seen_frame=%llu",
                      s.vertex ? "vs" : "ps", static_cast<unsigned long long>(s.hash),
                      s.version, static_cast<unsigned long long>(bytes),
                      static_cast<unsigned long long>(frame.frame_index));
        trace_shim_msg("D3DSHADER", buf);
    }

    for (uint64_t hash : decls) {
        bool is_new = false;
        {
            std::lock_guard<std::mutex> guard(d.lock);
            if (d.decl_lines < kMaxDeclLines && d.decl_hashes.insert(hash).second) {
                ++d.decl_lines;
                is_new = true;
            }
        }
        if (!is_new) {
            continue;
        }
        // The element text comes from the live declaration. A released
        // declaration just prints "elements=?".
        std::string elems = "elements=?";
        uint32_t count = 0;
        for (const DrawRecord& rec : frame.draws) {
            if (rec.vertex_declaration_hash != hash) {
                continue;
            }
            count = rec.vertex_declaration_elements;
            d3d9res::ResourceView v{};
            if (d3d9res::lookup(rec.vertex_declaration, &v)) {
                elems = format_declaration(v);
            }
            break;
        }
        char buf[200];
        std::snprintf(buf, sizeof(buf), "decl hash=%016llx elements=%u first_seen_frame=%llu",
                      static_cast<unsigned long long>(hash), count,
                      static_cast<unsigned long long>(frame.frame_index));
        std::string line(buf);
        line += " ";
        line += elems;
        trace_shim_msg("D3DSHADER", line);
    }
}

// ---- summary formatting ---------------------------------------------------
void appendf(std::string& out, const char* fmt, ...) noexcept {  // NOLINT: printf-style helper
    char buf[512];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    out += buf;
}

struct ComboStat {
    uint64_t vs = 0;
    uint64_t ps = 0;
    uint64_t decl = 0;
    uint64_t count = 0;
};

struct StateStat {
    uint32_t zenable = 0;
    uint32_t zwrite = 0;
    uint32_t zfunc = 0;
    uint32_t blend = 0;
    uint32_t src = 0;
    uint32_t dest = 0;
    uint32_t op = 0;
    uint64_t count = 0;
};

uint64_t mix64(uint64_t h) noexcept {
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    return h;
}

}  // namespace

// ---- frame API ------------------------------------------------------------
void recorder_set_hooks(DrawHook draw, ClearHook clear) noexcept {
    g_draw_hook.store(draw, std::memory_order_release);
    g_clear_hook.store(clear, std::memory_order_release);
}

void notify_present() noexcept {
    RecorderState& r = rec_state();
    FrameRecording* finished = nullptr;
    {
        std::lock_guard<std::mutex> guard(r.lock);
        if (r.current != kNone) {
            const uint32_t idx = r.current;
            FrameRecording& frame = r.frames[idx];
            r.current = kNone;
            if (!frame.draws.empty() || !frame.clears.empty()) {
                r.queue.push_back(idx);
                g_last.store(&frame, std::memory_order_release);
                while (r.queue.size() > kQueueMax) {
                    const uint32_t old = r.queue.front();
                    r.queue.pop_front();
                    r.used[old] = false;
                    reset_frame(r.frames[old]);
                    g_frames_dropped.fetch_add(1, std::memory_order_relaxed);
                }
                finished = &frame;
            } else {
                // An empty frame keeps its slot, so an idle Present does not
                // push earlier frames out of the queue.
                r.used[idx] = false;
                reset_frame(frame);
            }
        }
        start_frame_locked(r);
    }

    const uint64_t presents = g_presents.fetch_add(1, std::memory_order_relaxed) + 1;
    if (finished == nullptr) {
        return;
    }
    scan_new_resources(*finished);
    if (presents % kDiagEveryPresents == 0) {
        trace_shim_msg("D3DREC", build_frame_summary(*finished));
    }
}

FrameRecording* recorder_peek_last_frame() noexcept {
    return g_last.load(std::memory_order_acquire);
}

FrameRecording* recorder_pop_frame() noexcept {
    RecorderState& r = rec_state();
    std::lock_guard<std::mutex> guard(r.lock);
    if (r.queue.empty()) {
        return nullptr;
    }
    const uint32_t idx = r.queue.front();
    r.queue.pop_front();
    g_frames_consumed.fetch_add(1, std::memory_order_relaxed);
    return &r.frames[idx];
}

void recorder_release_frame(FrameRecording* frame) noexcept {
    RecorderState& r = rec_state();
    std::lock_guard<std::mutex> guard(r.lock);
    for (uint32_t i = 0; i < kPoolSize; ++i) {
        if (&r.frames[i] == frame) {
            reset_frame(r.frames[i]);
            r.used[i] = false;
            if (g_last.load(std::memory_order_relaxed) == frame) {
                g_last.store(nullptr, std::memory_order_release);
            }
            return;
        }
    }
}

void recorder_reset() noexcept {
    RecorderState& r = rec_state();
    std::lock_guard<std::mutex> guard(r.lock);
    for (uint32_t i = 0; i < kPoolSize; ++i) {
        reset_frame(r.frames[i]);
        r.used[i] = false;
    }
    r.queue.clear();
    r.current = kNone;
    g_last.store(nullptr, std::memory_order_release);
}

void recorder_set_frame_limits_for_test(uint32_t max_draws, size_t arena_bytes) noexcept {
    g_max_draws_per_frame.store(max_draws != 0 ? max_draws : kMaxDrawsPerFrame,
                                std::memory_order_relaxed);
    g_arena_cap_bytes.store(arena_bytes != 0 ? arena_bytes : kArenaCapBytes,
                            std::memory_order_relaxed);
}

RecorderStats recorder_stats() noexcept {
    RecorderStats s{};
    for (uint32_t i = 0; i < 5; ++i) {
        s.draws[i] = g_draws[i].load(std::memory_order_relaxed);
    }
    s.clears = g_clears.load(std::memory_order_relaxed);
    s.presents = g_presents.load(std::memory_order_relaxed);
    s.frames_dropped = g_frames_dropped.load(std::memory_order_relaxed);
    s.frames_consumed = g_frames_consumed.load(std::memory_order_relaxed);
    s.dropped_draws = g_dropped_draws.load(std::memory_order_relaxed);
    s.arena_overflow_bytes = g_arena_overflow_bytes.load(std::memory_order_relaxed);
    return s;
}

// ---- Clear and draw handlers ----------------------------------------------
void notify_clear(CPUContext* ctx) noexcept {
    g_clears.fetch_add(1, std::memory_order_relaxed);
    ClearRecord rec;
    rec.rect_count = static_cast<uint32_t>(ctx->rdx);
    rec.flags = static_cast<uint32_t>(ctx->r9);
    rec.color = static_cast<uint32_t>(stack_arg(ctx, 0));
    const uint64_t z_bits = stack_arg(ctx, 1);
    const uint32_t z_bits32 = static_cast<uint32_t>(z_bits);
    std::memcpy(&rec.z, &z_bits32, sizeof(rec.z));
    rec.stencil = static_cast<uint32_t>(stack_arg(ctx, 2));

    const uint64_t p_rects = ctx->r8;
    if (p_rects != 0 && rec.rect_count != 0 && rec.rect_count <= kClearRectMax) {
        const uint8_t* src = mem_translate(p_rects);
        for (uint32_t i = 0; i < rec.rect_count; ++i) {
            std::memcpy(rec.rects[i], src + static_cast<size_t>(i) * 16, 16);
        }
    }

    if (ClearHook hook = g_clear_hook.load(std::memory_order_acquire)) {
        hook(rec);
    }
    RecorderState& r = rec_state();
    std::lock_guard<std::mutex> guard(r.lock);
    FrameRecording* frame = current_or_new_locked(r);
    if (frame == nullptr) {
        return;
    }
    if (frame->clears.size() >= g_max_draws_per_frame.load(std::memory_order_relaxed)) {
        frame->flags |= kFrameDroppedDraws;
        ++frame->dropped_draws;
        return;
    }
    frame->clears.push_back(rec);
}

void draw_primitive(CPUContext* ctx) noexcept {
    g_draws[0].fetch_add(1, std::memory_order_relaxed);
    DrawRecord rec;
    rec.kind = static_cast<uint32_t>(DrawKind::Primitive);
    rec.primitive_type = static_cast<uint32_t>(ctx->rdx);
    rec.start_vertex = static_cast<uint32_t>(ctx->r8);
    rec.primitive_count = static_cast<uint32_t>(ctx->r9);
    fill_from_state(&rec);
    commit(&rec, nullptr, 0, nullptr, 0);
    ctx->rax = kS_OK;
}

void draw_indexed_primitive(CPUContext* ctx) noexcept {
    g_draws[1].fetch_add(1, std::memory_order_relaxed);
    DrawRecord rec;
    rec.kind = static_cast<uint32_t>(DrawKind::IndexedPrimitive);
    rec.primitive_type = static_cast<uint32_t>(ctx->rdx);
    rec.base_vertex = static_cast<uint32_t>(ctx->r8);
    rec.min_vertex = static_cast<uint32_t>(ctx->r9);
    rec.num_vertices = static_cast<uint32_t>(stack_arg(ctx, 0));  // arg 4: NumVertices
    rec.start_index = static_cast<uint32_t>(stack_arg(ctx, 1));   // arg 5: startIndex
    rec.primitive_count = static_cast<uint32_t>(stack_arg(ctx, 2));  // arg 6: PrimitiveCount
    fill_from_state(&rec);
    commit(&rec, nullptr, 0, nullptr, 0);
    ctx->rax = kS_OK;
}

void draw_primitive_up(CPUContext* ctx) noexcept {
    g_draws[2].fetch_add(1, std::memory_order_relaxed);
    DrawRecord rec;
    rec.kind = static_cast<uint32_t>(DrawKind::PrimitiveUp);
    rec.primitive_type = static_cast<uint32_t>(ctx->rdx);
    rec.primitive_count = static_cast<uint32_t>(ctx->r8);
    const uint64_t data = ctx->r9;
    const uint32_t stride = static_cast<uint32_t>(stack_arg(ctx, 0));  // arg 4
    rec.flags |= kDrawUsesUP;
    rec.up_stride = stride;
    fill_from_state(&rec);

    const uint64_t verts = vertex_count_for(rec.primitive_type, rec.primitive_count);
    const uint8_t* src = guest_ptr(data);
    const uint64_t bytes = (src != nullptr) ? copy_bytes(verts, stride) : 0;
    commit(&rec, src, bytes, nullptr, 0);
    ctx->rax = kS_OK;
}

void draw_indexed_primitive_up(CPUContext* ctx) noexcept {
    g_draws[3].fetch_add(1, std::memory_order_relaxed);
    DrawRecord rec;
    rec.kind = static_cast<uint32_t>(DrawKind::IndexedPrimitiveUp);
    rec.primitive_type = static_cast<uint32_t>(ctx->rdx);
    rec.min_vertex = static_cast<uint32_t>(ctx->r8);
    rec.num_vertices = static_cast<uint32_t>(ctx->r9);
    rec.primitive_count = static_cast<uint32_t>(stack_arg(ctx, 0));  // arg 4
    const uint64_t index_data = stack_arg(ctx, 1);                   // arg 5
    rec.index_format = static_cast<uint32_t>(stack_arg(ctx, 2));     // arg 6
    const uint64_t vertex_data = stack_arg(ctx, 3);                  // arg 7
    const uint32_t stride = static_cast<uint32_t>(stack_arg(ctx, 4));  // arg 8
    rec.flags |= kDrawUsesUP;
    rec.up_stride = stride;
    fill_from_state(&rec);

    const uint64_t indices = index_count_for(rec.primitive_type, rec.primitive_count);
    const uint32_t index_size = (rec.index_format == 102) ? 4u : 2u;  // D3DFMT_INDEX16=101, INDEX32=102
    const uint8_t* idx_src = guest_ptr(index_data);
    const uint8_t* vtx_src = guest_ptr(vertex_data);
    const uint64_t idx_bytes = (idx_src != nullptr) ? copy_bytes(indices, index_size) : 0;
    const uint64_t vtx_bytes =
        (vtx_src != nullptr) ? copy_bytes(static_cast<uint64_t>(rec.min_vertex) + rec.num_vertices, stride) : 0;
    commit(&rec, vtx_src, vtx_bytes, idx_src, idx_bytes);
    ctx->rax = kS_OK;
}

void process_vertices(CPUContext* ctx) noexcept {
    g_draws[4].fetch_add(1, std::memory_order_relaxed);
    ctx->rax = kS_OK;
}

// ---- diagnostics line -----------------------------------------------------
std::string build_frame_summary(const FrameRecording& frame) noexcept {
    uint64_t type_count[8] = {};
    for (const DrawRecord& rec : frame.draws) {
        if (rec.primitive_type < 8) {
            ++type_count[rec.primitive_type];
        }
    }
    uint64_t tris = 0;
    bool uses_up = false;
    std::unordered_map<uint64_t, uint64_t> combo_index;  // key -> index into combo_list
    std::vector<ComboStat> combos;
    std::unordered_map<uint64_t, uint64_t> texture_use;
    std::unordered_map<uint32_t, uint64_t> texture_format_use;
    std::unordered_map<uint64_t, uint64_t> rt_size_use;
    std::unordered_map<uint64_t, uint64_t> state_index;
    std::vector<StateStat> states;

    for (const DrawRecord& rec : frame.draws) {
        if (rec.primitive_type >= kPtTriangleList && rec.primitive_type <= kPtTriangleFan) {
            tris += rec.primitive_count;
        }
        if ((rec.flags & kDrawUsesUP) != 0) {
            uses_up = true;
        }
        const uint64_t key = mix64(rec.vertex_shader_hash * 0x9E3779B97F4A7C15ULL ^
                                   mix64(rec.pixel_shader_hash) ^
                                   mix64(rec.vertex_declaration_hash));
        auto it = combo_index.find(key);
        if (it == combo_index.end()) {
            combo_index.emplace(key, combos.size());
            ComboStat c;
            c.vs = rec.vertex_shader_hash;
            c.ps = rec.pixel_shader_hash;
            c.decl = rec.vertex_declaration_hash;
            c.count = 1;
            combos.push_back(c);
        } else {
            ++combos[it->second].count;
        }
        for (uint32_t i = 0; i < kMaxSamplers; ++i) {
            if (rec.textures[i].texture != 0) {
                ++texture_use[rec.textures[i].texture];
                if (rec.textures[i].valid != 0) {
                    ++texture_format_use[rec.textures[i].format];
                }
            }
        }
        if (rec.render_target_valid != 0) {
            const uint64_t size_key = (static_cast<uint64_t>(rec.rt_width) << 32) | rec.rt_height;
            ++rt_size_use[size_key];
        }
        const uint64_t state_key = mix64(rec.rs.zenable * 0x9E3779B1ULL ^
                                         (rec.rs.z_write_enable * 0x85EBCA6BULL) ^
                                         (rec.rs.zfunc * 0xC2B2AE35ULL) ^
                                         (rec.rs.alpha_blend_enable * 0x27D4EB2FULL) ^
                                         (rec.rs.src_blend * 0x165667B1ULL) ^
                                         (rec.rs.dest_blend * 0x9E3779B9ULL) ^
                                         (rec.rs.blend_op * 0x2545F491ULL));
        auto sit = state_index.find(state_key);
        if (sit == state_index.end()) {
            state_index.emplace(state_key, states.size());
            StateStat s;
            s.zenable = rec.rs.zenable;
            s.zwrite = rec.rs.z_write_enable;
            s.zfunc = rec.rs.zfunc;
            s.blend = rec.rs.alpha_blend_enable;
            s.src = rec.rs.src_blend;
            s.dest = rec.rs.dest_blend;
            s.op = rec.rs.blend_op;
            s.count = 1;
            states.push_back(s);
        } else {
            ++states[sit->second].count;
        }
    }

    std::sort(combos.begin(), combos.end(), [](const ComboStat& a, const ComboStat& b) {
        if (a.count != b.count) {
            return a.count > b.count;
        }
        if (a.vs != b.vs) return a.vs < b.vs;
        if (a.ps != b.ps) return a.ps < b.ps;
        return a.decl < b.decl;
    });
    std::sort(states.begin(), states.end(), [](const StateStat& a, const StateStat& b) {
        if (a.count != b.count) {
            return a.count > b.count;
        }
        return a.zfunc < b.zfunc;
    });
    std::vector<std::pair<uint32_t, uint64_t>> formats(texture_format_use.begin(),
                                                       texture_format_use.end());
    std::sort(formats.begin(), formats.end(), [](const auto& a, const auto& b) {
        if (a.second != b.second) return a.second > b.second;
        return a.first < b.first;
    });
    std::vector<std::pair<uint64_t, uint64_t>> rt_sizes(rt_size_use.begin(), rt_size_use.end());
    std::sort(rt_sizes.begin(), rt_sizes.end(), [](const auto& a, const auto& b) {
        if (a.second != b.second) return a.second > b.second;
        return a.first > b.first;
    });

    std::string out;
    appendf(out, "frame=%llu draws=%zu tris=%llu up=%s clears=%zu combos=%zu tex=%zu",
            static_cast<unsigned long long>(frame.frame_index), frame.draws.size(),
            static_cast<unsigned long long>(tris), uses_up ? "yes" : "no", frame.clears.size(),
            combos.size(), texture_use.size());

    out += " types{";
    bool first = true;
    for (uint32_t t = 1; t < 8; ++t) {
        if (type_count[t] == 0) {
            continue;
        }
        appendf(out, "%s%u=%llu", first ? "" : ",", static_cast<unsigned>(t),
                static_cast<unsigned long long>(type_count[t]));
        first = false;
    }
    out += "}";

    out += " rt{";
    first = true;
    for (size_t i = 0; i < rt_sizes.size() && i < 4; ++i) {
        appendf(out, "%s%ux%u=%llu", first ? "" : ",",
                static_cast<unsigned>(rt_sizes[i].first >> 32),
                static_cast<unsigned>(rt_sizes[i].first & 0xFFFFFFFFULL),
                static_cast<unsigned long long>(rt_sizes[i].second));
        first = false;
    }
    out += "}";

    out += " top{";
    for (size_t i = 0; i < combos.size() && i < 8; ++i) {
        if (i != 0) {
            out += "; ";
        }
        appendf(out, "vs=%016llx ps=%016llx decl=%016llx n=%llu",
                static_cast<unsigned long long>(combos[i].vs),
                static_cast<unsigned long long>(combos[i].ps),
                static_cast<unsigned long long>(combos[i].decl),
                static_cast<unsigned long long>(combos[i].count));
    }
    out += "}";

    out += " texfmt{";
    for (size_t i = 0; i < formats.size() && i < 6; ++i) {
        appendf(out, "%s%u=%llu", (i == 0) ? "" : ",", static_cast<unsigned>(formats[i].first),
                static_cast<unsigned long long>(formats[i].second));
    }
    out += "}";

    out += " states{";
    for (size_t i = 0; i < states.size() && i < 3; ++i) {
        if (i != 0) {
            out += "; ";
        }
        appendf(out, "z=%u/%u/%u blend=%u/%u/%u/%u n=%llu", static_cast<unsigned>(states[i].zenable),
                static_cast<unsigned>(states[i].zwrite), static_cast<unsigned>(states[i].zfunc),
                static_cast<unsigned>(states[i].blend), static_cast<unsigned>(states[i].src),
                static_cast<unsigned>(states[i].dest), static_cast<unsigned>(states[i].op),
                static_cast<unsigned long long>(states[i].count));
    }
    out += "}";

    appendf(out, " drops{draws=%llu arena_bytes=%llu flags=%u}",
            static_cast<unsigned long long>(frame.dropped_draws),
            static_cast<unsigned long long>(frame.dropped_arena_bytes),
            static_cast<unsigned>(frame.flags));
    return out;
}

}  // namespace outlast::shims::d3d9rec

extern "C" void outlast_dump_d3d_rec_calls() noexcept {
    using namespace outlast::shims;
    using namespace outlast::shims::d3d9rec;
    const RecorderStats s = recorder_stats();
    char buf[512];
    std::snprintf(
        buf, sizeof(buf),
        "draws 81=%llu 82=%llu 83=%llu 84=%llu 85=%llu clears=%llu presents=%llu "
        "frames_dropped=%llu consumed=%llu dropped_draws=%llu arena_overflow=%llu",
        static_cast<unsigned long long>(s.draws[0]), static_cast<unsigned long long>(s.draws[1]),
        static_cast<unsigned long long>(s.draws[2]), static_cast<unsigned long long>(s.draws[3]),
        static_cast<unsigned long long>(s.draws[4]), static_cast<unsigned long long>(s.clears),
        static_cast<unsigned long long>(s.presents),
        static_cast<unsigned long long>(s.frames_dropped),
        static_cast<unsigned long long>(s.frames_consumed),
        static_cast<unsigned long long>(s.dropped_draws),
        static_cast<unsigned long long>(s.arena_overflow_bytes));
    trace_shim_msg("D3DREC", buf);

    if (const FrameRecording* last = recorder_peek_last_frame()) {
        trace_shim_msg("D3DREC", build_frame_summary(*last));
    }
}
