// Stateful IDirect3DDevice9 layer: remembers what the Set* methods stored and
// answers the Get* methods from that store instead of leaving guest memory
// untouched (which made the game read back garbage).
//
// No Vulkan here. One std::mutex protects the whole device state, and no handler
// calls out to other code while it holds the lock.

#include "d3d9_state.h"
#include "shim_registry.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

namespace outlast::shims::d3d9 {
namespace {

constexpr uint64_t kS_OK = 0;
constexpr uint64_t kD3DERR_INVALIDCALL = 0x8876086CULL;
constexpr uint32_t kD3DSBT_ALL = 1;
constexpr uint32_t kD3DSBT_PIXELSTATE = 2;
constexpr uint32_t kD3DSBT_VERTEXSTATE = 3;

constexpr uint32_t kRenderStateCount = 210;       // D3DRS_ZENABLE(0) .. D3DRS_BLENDOPALPHA(209)
constexpr uint32_t kTransformCount = 512;         // 2, 3, 16..23 and WORLD0..255 (256..511)
constexpr uint32_t kClipPlaneCount = 6;
constexpr uint32_t kLightCount = 256;
constexpr uint32_t kLightBytes = 104;             // sizeof(D3DLIGHT9)
constexpr uint32_t kMaterialBytes = 68;           // sizeof(D3DMATERIAL9)
constexpr uint32_t kStreamCount = 16;
constexpr uint32_t kTexStageStages = 8;
constexpr uint32_t kTexStageTypes = 33;           // D3DTSS types 1..32
constexpr uint32_t kSamplerSlots = 20;            // samplers 0..15 and 257..260
constexpr uint32_t kSamplerTypes = 14;            // D3DSAMP types 1..13
constexpr uint32_t kMaxTexStages = 16;
constexpr uint32_t kVsFloatCount = 256;
constexpr uint32_t kPsFloatCount = 224;
constexpr uint32_t kShaderIntCount = 16;
constexpr uint32_t kShaderBoolCount = 16;

// ---- guest argument helpers ----------------------------------------------
// Win64: rcx = this, rdx/r8/r9 = args 1..3, then [rsp+0x28], [rsp+0x30], ...
uint64_t stack_arg(CPUContext* ctx, uint32_t index) noexcept {
    if (ctx->rsp == 0) {
        return 0;
    }
    return mem_read<uint64_t>(ctx->rsp + 0x28 + 8ULL * index);
}

void copy_in(uint64_t va, void* dst, size_t bytes) noexcept {
    if (va == 0 || dst == nullptr) {
        return;
    }
    std::memcpy(dst, mem_translate(va), bytes);
}

void copy_out(uint64_t va, const void* src, size_t bytes) noexcept {
    if (va == 0 || src == nullptr) {
        return;
    }
    std::memcpy(mem_translate(va), src, bytes);
}

// ---- state storage ------------------------------------------------------
struct StreamSource {
    uint64_t buffer = 0;
    uint32_t offset = 0;
    uint32_t stride = 0;
};

// Which parts of the device state a state block captures.
enum Section : uint32_t {
    kSecVertex = 1,
    kSecPixel = 2,
    kSecCommon = 4,
};

struct StateData {
    float transforms[kTransformCount * 16];
    uint32_t viewport[4];       // X, Y, Width, Height
    float viewport_min_z;
    float viewport_max_z;
    int32_t scissor[4];         // RECT
    uint8_t material[kMaterialBytes];
    uint8_t lights[kLightCount * kLightBytes];
    uint8_t light_enabled[kLightCount];
    uint32_t light_high_water;  // highest light index touched + 1
    float clip_planes[kClipPlaneCount * 4];
    uint32_t render_state[kRenderStateCount];
    uint32_t clip_union;
    uint32_t clip_intersection;
    uint64_t textures[kMaxTexStages + 4];           // 0..15 then 257..260
    uint32_t tex_stage_state[kTexStageStages][kTexStageTypes];
    uint32_t sampler_state[kSamplerSlots][kSamplerTypes];
    uint64_t vertex_declaration;
    uint32_t fvf;
    uint64_t vertex_shader;
    uint64_t pixel_shader;
    float vs_float[kVsFloatCount * 4];
    int32_t vs_int[kShaderIntCount * 4];
    uint32_t vs_bool[kShaderBoolCount];
    float ps_float[kPsFloatCount * 4];
    int32_t ps_int[kShaderIntCount * 4];
    uint32_t ps_bool[kShaderBoolCount];
    StreamSource streams[kStreamCount];
    uint32_t stream_freq[kStreamCount];
    uint64_t index_buffer;
    uint32_t software_vertex_processing;
    float npatch_mode;
};

struct StateBlock;

struct DeviceState {
    std::mutex lock;
    StateData data;
    StateBlock* recording = nullptr;  // non-null between BeginStateBlock and EndStateBlock
    DeviceState() noexcept;
};

// The state block object is guest visible: offset 0 is the vtable pointer, so
// the shim's com_add_ref/com_release (which expect {vtbl, ref}) keep working.
struct Vtable {
    uint64_t methods[128];
};

struct StateBlock {
    const Vtable* vtbl;
    uint32_t ref;
    uint32_t type;
    uint32_t recording;
    uint64_t device_va;
    StateData captured;
};

std::atomic<uint32_t> g_slot_calls[128];

// Bumped by every shader-constant Set* call and by state block Apply. The draw
// recorder stores these counters instead of copying the constant registers.
std::atomic<uint64_t> g_vs_const_generation{0};
std::atomic<uint64_t> g_ps_const_generation{0};

inline void note_slot(uint32_t slot) noexcept {
    if (slot < 128) {
        g_slot_calls[slot].fetch_add(1, std::memory_order_relaxed);
    }
}

bool valid_transform(uint32_t state) noexcept {
    return state == 2 || state == 3 || (state >= 16 && state <= 23) || (state >= 256 && state <= 511);
}

// stage 0..15 -> 0..15, stage 257..260 -> 16..19
int tex_slot(uint64_t stage) noexcept {
    if (stage < kMaxTexStages) {
        return static_cast<int>(stage);
    }
    if (stage >= 257 && stage <= 260) {
        return static_cast<int>(kMaxTexStages + (stage - 257));
    }
    return -1;
}

// sampler 0..15 -> 0..15, sampler 257..260 -> 16..19
int sampler_slot(uint64_t sampler) noexcept {
    if (sampler < kMaxTexStages) {
        return static_cast<int>(sampler);
    }
    if (sampler >= 257 && sampler <= 260) {
        return static_cast<int>(kMaxTexStages + (sampler - 257));
    }
    return -1;
}

void set_identity(float* m) noexcept {
    std::memset(m, 0, 16 * sizeof(float));
    m[0] = 1.0f;
    m[5] = 1.0f;
    m[10] = 1.0f;
    m[15] = 1.0f;
}

// D3D9 power-on defaults. Sources: d3d9 documentation of D3D9 default render
// states and sampler states. Keep in sync with the table in D3D9_STATE.md.
DeviceState::DeviceState() noexcept {
    std::memset(&data, 0, sizeof(data));
    for (uint32_t i = 0; i < kTransformCount; ++i) {
        set_identity(&data.transforms[i * 16]);
    }
    data.viewport[0] = 0;
    data.viewport[1] = 0;
    data.viewport[2] = outlast::shims::render_size().w;
    data.viewport[3] = outlast::shims::render_size().h;
    data.viewport_min_z = 0.0f;
    data.viewport_max_z = 1.0f;
    data.scissor[0] = 0;
    data.scissor[1] = 0;
    data.scissor[2] = outlast::shims::render_size().w;
    data.scissor[3] = outlast::shims::render_size().h;

    // D3D9 default render states (index: D3D9 header value).
    const struct {
        uint32_t index;
        uint32_t value;  // float states are given as their bit pattern
    } kRenderDefaults[] = {
        {7, 1},             // D3DRS_ZENABLE            = D3DZB_TRUE
        {8, 3},             // D3DRS_FILLMODE           = D3DFILL_SOLID
        {9, 2},             // D3DRS_SHADEMODE          = D3DSHADE_GOURAUD
        {14, 1},            // D3DRS_ZWRITEENABLE       = TRUE
        {15, 0},            // D3DRS_ALPHATESTENABLE    = FALSE
        {16, 1},            // D3DRS_LASTPIXEL          = TRUE
        {19, 2},            // D3DRS_SRCBLEND           = D3DBLEND_ONE
        {20, 1},            // D3DRS_DESTBLEND          = D3DBLEND_ZERO
        {22, 3},            // D3DRS_CULLMODE           = D3DCULL_CCW
        {23, 4},            // D3DRS_ZFUNC              = D3DCMP_LESSEQUAL
        {24, 0},            // D3DRS_ALPHAREF
        {25, 8},            // D3DRS_ALPHAFUNC          = D3DCMP_ALWAYS
        {26, 0},            // D3DRS_DITHERENABLE       = FALSE
        {27, 0},            // D3DRS_ALPHABLENDENABLE   = FALSE
        {28, 0},            // D3DRS_FOGENABLE          = FALSE
        {29, 0},            // D3DRS_SPECULARENABLE     = FALSE
        {52, 0},            // D3DRS_STENCILENABLE      = FALSE
        {53, 1},            // D3DRS_STENCILFAIL        = D3DSTENCILOP_KEEP
        {54, 1},            // D3DRS_STENCILZFAIL       = D3DSTENCILOP_KEEP
        {55, 1},            // D3DRS_STENCILPASS        = D3DSTENCILOP_KEEP
        {56, 8},            // D3DRS_STENCILFUNC        = D3DCMP_ALWAYS
        {57, 0},            // D3DRS_STENCILREF
        {58, 0xFFFFFFFFU},  // D3DRS_STENCILMASK
        {59, 0xFFFFFFFFU},  // D3DRS_STENCILWRITEMASK
        {60, 0xFFFFFFFFU},  // D3DRS_TEXTUREFACTOR      = white
        {136, 1},           // D3DRS_CLIPPING           = TRUE
        {137, 1},           // D3DRS_LIGHTING           = TRUE
        {139, 0},           // D3DRS_AMBIENT
        {141, 1},           // D3DRS_COLORVERTEX        = TRUE
        {142, 1},           // D3DRS_LOCALVIEWER        = TRUE
        {143, 0},           // D3DRS_NORMALIZENORMALS   = FALSE
        {145, 1},           // D3DRS_DIFFUSEMATERIALSOURCE  = D3DMCS_COLOR1
        {146, 2},           // D3DRS_SPECULARMATERIALSOURCE = D3DMCS_COLOR2
        {147, 0},           // D3DRS_AMBIENTMATERIALSOURCE
        {148, 0},           // D3DRS_EMISSIVEMATERIALSOURCE
        {151, 0},           // D3DRS_VERTEXBLEND        = D3DVBF_DISABLE
        {152, 0},           // D3DRS_CLIPPLANEENABLE    = 0
        {154, 0x3F800000U}, // D3DRS_POINTSIZE          = 1.0f
        {155, 0x3F800000U}, // D3DRS_POINTSIZE_MIN      = 1.0f
        {156, 0},           // D3DRS_POINTSPRITEENABLE
        {157, 0},           // D3DRS_POINTSCALEENABLE
        {158, 0x3F800000U}, // D3DRS_POINTSCALE_A       = 1.0f
        {159, 0},           // D3DRS_POINTSCALE_B       = 0.0f
        {160, 0},           // D3DRS_POINTSCALE_C       = 0.0f
        {161, 1},           // D3DRS_MULTISAMPLEANTIALIAS = TRUE
        {162, 0xFFFFFFFFU}, // D3DRS_MULTISAMPLEMASK
        {163, 0},           // D3DRS_PATCHEDGESTYLE     = D3DPATCHEDGE_DISCRETE
        {166, 0x42800000U}, // D3DRS_POINTSIZE_MAX      = 64.0f
        {167, 0},           // D3DRS_INDEXEDVERTEXBLENDENABLE = FALSE
        {168, 0xF},         // D3DRS_COLORWRITEENABLE   = all channels
        {170, 0},           // D3DRS_TWEENFACTOR
        {171, 1},           // D3DRS_BLENDOP            = D3DBLENDOP_ADD
        {174, 0},           // D3DRS_SCISSORTESTENABLE  = FALSE
        {175, 0},           // D3DRS_SLOPESCALEDEPTHBIAS = 0.0f
        {176, 0},           // D3DRS_ANTIALIASEDLINEENABLE = FALSE
        {185, 0},           // D3DRS_TWOSIDEDSTENCILMODE = FALSE
        {186, 1},           // D3DRS_CCW_STENCILFAIL     = KEEP
        {187, 1},           // D3DRS_CCW_STENCILZFAIL    = KEEP
        {188, 1},           // D3DRS_CCW_STENCILPASS     = KEEP
        {189, 8},           // D3DRS_CCW_STENCILFUNC     = ALWAYS
        {195, 0},           // D3DRS_DEPTHBIAS          = 0.0f
        {206, 0},           // D3DRS_SEPARATEALPHABLENDENABLE = FALSE
        {207, 2},           // D3DRS_SRCBLENDALPHA       = ONE
        {208, 1},           // D3DRS_DESTBLENDALPHA      = ZERO
        {209, 1},           // D3DRS_BLENDOPALPHA        = ADD
    };
    for (auto& d : kRenderDefaults) {
        data.render_state[d.index] = d.value;
    }

    // D3D9 default sampler states: wrap addressing, point filtering, no mips.
    for (uint32_t s = 0; s < kSamplerSlots; ++s) {
        data.sampler_state[s][1] = 1;  // D3DSAMP_ADDRESSU = D3DTADDRESS_WRAP
        data.sampler_state[s][2] = 1;  // D3DSAMP_ADDRESSV = D3DTADDRESS_WRAP
        data.sampler_state[s][3] = 1;  // D3DSAMP_ADDRESSW = D3DTADDRESS_WRAP
        data.sampler_state[s][4] = 0;  // D3DSAMP_BORDERCOLOR = 0x00000000
        data.sampler_state[s][5] = 1;  // D3DSAMP_MAGFILTER = D3DTEXF_POINT
        data.sampler_state[s][6] = 1;  // D3DSAMP_MINFILTER = D3DTEXF_POINT
        data.sampler_state[s][7] = 0;  // D3DSAMP_MIPFILTER = D3DTEXF_NONE
        data.sampler_state[s][8] = 0;  // D3DSAMP_MIPMAPLODBIAS = 0.0f
        data.sampler_state[s][9] = 0;  // D3DSAMP_MAXMIPLEVEL = 0
        data.sampler_state[s][10] = 1; // D3DSAMP_MAXANISOTROPY = 1
    }
    for (uint32_t s = 0; s < kStreamCount; ++s) {
        data.stream_freq[s] = 1;
    }
    data.software_vertex_processing = 0;
    data.npatch_mode = 0.0f;
}

DeviceState& state() noexcept {
    static DeviceState device_state;
    return device_state;
}

// ---- capture helpers ----------------------------------------------------
void copy_common(StateData& dst, const StateData& src) noexcept {
    std::memcpy(dst.render_state, src.render_state, sizeof(dst.render_state));
    std::memcpy(dst.material, src.material, sizeof(dst.material));
    std::memcpy(dst.lights, src.lights, sizeof(dst.lights));
    std::memcpy(dst.light_enabled, src.light_enabled, sizeof(dst.light_enabled));
    dst.light_high_water = src.light_high_water;
    std::memcpy(dst.clip_planes, src.clip_planes, sizeof(dst.clip_planes));
    std::memcpy(dst.viewport, src.viewport, sizeof(dst.viewport));
    dst.viewport_min_z = src.viewport_min_z;
    dst.viewport_max_z = src.viewport_max_z;
    std::memcpy(dst.scissor, src.scissor, sizeof(dst.scissor));
    dst.clip_union = src.clip_union;
    dst.clip_intersection = src.clip_intersection;
}

void copy_vertex(StateData& dst, const StateData& src) noexcept {
    std::memcpy(dst.transforms, src.transforms, sizeof(dst.transforms));
    std::memcpy(dst.streams, src.streams, sizeof(dst.streams));
    std::memcpy(dst.stream_freq, src.stream_freq, sizeof(dst.stream_freq));
    dst.index_buffer = src.index_buffer;
    dst.vertex_declaration = src.vertex_declaration;
    dst.fvf = src.fvf;
    dst.vertex_shader = src.vertex_shader;
    std::memcpy(dst.vs_float, src.vs_float, sizeof(dst.vs_float));
    std::memcpy(dst.vs_int, src.vs_int, sizeof(dst.vs_int));
    std::memcpy(dst.vs_bool, src.vs_bool, sizeof(dst.vs_bool));
    dst.software_vertex_processing = src.software_vertex_processing;
    dst.npatch_mode = src.npatch_mode;
}

void copy_pixel(StateData& dst, const StateData& src) noexcept {
    std::memcpy(dst.textures, src.textures, sizeof(dst.textures));
    std::memcpy(dst.tex_stage_state, src.tex_stage_state, sizeof(dst.tex_stage_state));
    std::memcpy(dst.sampler_state, src.sampler_state, sizeof(dst.sampler_state));
    dst.pixel_shader = src.pixel_shader;
    std::memcpy(dst.ps_float, src.ps_float, sizeof(dst.ps_float));
    std::memcpy(dst.ps_int, src.ps_int, sizeof(dst.ps_int));
    std::memcpy(dst.ps_bool, src.ps_bool, sizeof(dst.ps_bool));
}

void capture_into(StateData& dst, const StateData& src, uint32_t sections) noexcept {
    if (sections & kSecVertex) copy_vertex(dst, src);
    if (sections & kSecPixel) copy_pixel(dst, src);
    if (sections & kSecCommon) copy_common(dst, src);
}

// Runs `fn` on the live state and, while a state block records, on its capture set.
template <typename Fn>
void apply_state(Fn fn) noexcept {
    DeviceState& ds = state();
    std::lock_guard<std::mutex> guard(ds.lock);
    if (ds.recording != nullptr) {
        fn(ds.recording->captured);
        return;
    }
    fn(ds.data);
}

template <typename Fn>
void read_state(Fn fn) noexcept {
    DeviceState& ds = state();
    std::lock_guard<std::mutex> guard(ds.lock);
    fn(static_cast<const StateData&>(ds.data));
}

const Vtable* state_block_vtable() noexcept;

StateBlock* state_block_from(uint64_t va) noexcept {
    if (va == 0) {
        return nullptr;
    }
    return reinterpret_cast<StateBlock*>(mem_translate(va));
}

StateBlock* new_state_block(uint32_t type, uint64_t device_va) noexcept {
    auto* sb = new StateBlock();
    sb->vtbl = state_block_vtable();
    sb->ref = 1;
    sb->type = type;
    sb->recording = 0;
    sb->device_va = device_va;
    std::memset(&sb->captured, 0, sizeof(sb->captured));
    return sb;
}

}  // namespace

// ---- IDirect3DDevice9: caps, cursor and misc -----------------------------

void device_test_cooperative_level(CPUContext* ctx) noexcept {
    note_slot(3);
    ctx->rax = kS_OK;
}

void device_get_available_texture_mem(CPUContext* ctx) noexcept {
    note_slot(4);
    ctx->rax = 1024ULL * 1024ULL * 1024ULL;  // 1 GiB, a plain number, not an HRESULT
}

void device_evict_managed_resources(CPUContext* ctx) noexcept {
    note_slot(5);
    ctx->rax = kS_OK;
}

// GetDisplayMode(this, iSwapChain, pMode): r8 = pMode.
void device_get_display_mode(CPUContext* ctx) noexcept {
    note_slot(8);
    const uint64_t out = ctx->r8;
    if (out == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    mem_write<uint32_t>(out + 0, outlast::shims::render_size().w);  // Width
    mem_write<uint32_t>(out + 4, outlast::shims::render_size().h);  // Height
    mem_write<uint32_t>(out + 8, 60);    // RefreshRate
    mem_write<uint32_t>(out + 12, 22);   // D3DFMT_X8R8G8B8
    ctx->rax = kS_OK;
}

void device_set_cursor_properties(CPUContext* ctx) noexcept {
    note_slot(10);
    (void)ctx->rdx;  // XHotSpot
    (void)ctx->r8;   // YHotSpot
    (void)ctx->r9;   // pCursorBitmap: stored nowhere, the cursor is not drawn
    ctx->rax = kS_OK;
}

void device_set_cursor_position(CPUContext* ctx) noexcept {
    note_slot(11);
    ctx->rax = kS_OK;
}

void device_show_cursor(CPUContext* ctx) noexcept {
    note_slot(12);
    ctx->rax = 0;  // D3D returns the new show counter; the game only checks S_OK-ish truth
}

void device_set_dialog_box_mode(CPUContext* ctx) noexcept {
    note_slot(20);
    ctx->rax = kS_OK;
}

// ---- transforms ---------------------------------------------------------

void device_set_transform(CPUContext* ctx) noexcept {
    note_slot(44);
    const uint32_t which = static_cast<uint32_t>(ctx->rdx);
    if (!valid_transform(which) || ctx->r8 == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    apply_state([&](StateData& s) {
        copy_in(ctx->r8, &s.transforms[which * 16], 16 * sizeof(float));
    });
    ctx->rax = kS_OK;
}

void device_get_transform(CPUContext* ctx) noexcept {
    note_slot(45);
    const uint32_t which = static_cast<uint32_t>(ctx->rdx);
    if (!valid_transform(which) || ctx->r8 == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    read_state([&](const StateData& s) {
        copy_out(ctx->r8, &s.transforms[which * 16], 16 * sizeof(float));
    });
    ctx->rax = kS_OK;
}

// MultiplyTransform(this, State, pMatrix): stored = stored * given (row major).
void device_multiply_transform(CPUContext* ctx) noexcept {
    note_slot(46);
    const uint32_t which = static_cast<uint32_t>(ctx->rdx);
    if (!valid_transform(which) || ctx->r8 == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    float given[16];
    copy_in(ctx->r8, given, sizeof(given));
    apply_state([&](StateData& s) {
        float* dst = &s.transforms[which * 16];
        float out[16];
        for (int row = 0; row < 4; ++row) {
            for (int col = 0; col < 4; ++col) {
                float sum = 0.0f;
                for (int k = 0; k < 4; ++k) {
                    sum += dst[row * 4 + k] * given[k * 4 + col];
                }
                out[row * 4 + col] = sum;
            }
        }
        std::memcpy(dst, out, sizeof(out));
    });
    ctx->rax = kS_OK;
}

// ---- viewport, scissor --------------------------------------------------

void device_set_viewport(CPUContext* ctx) noexcept {
    note_slot(47);
    if (ctx->rdx == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    uint32_t vp[4];
    float z[2];
    copy_in(ctx->rdx, vp, sizeof(vp));
    copy_in(ctx->rdx + 16, z, sizeof(z));
    apply_state([&](StateData& s) {
        std::memcpy(s.viewport, vp, sizeof(vp));
        s.viewport_min_z = z[0];
        s.viewport_max_z = z[1];
    });
    ctx->rax = kS_OK;
}

void device_reset_viewport(uint32_t width, uint32_t height) noexcept {
    apply_state([&](StateData& s) {
        s.viewport[0] = 0;
        s.viewport[1] = 0;
        s.viewport[2] = width;
        s.viewport[3] = height;
        s.viewport_min_z = 0.0f;
        s.viewport_max_z = 1.0f;
        s.scissor[0] = 0;
        s.scissor[1] = 0;
        s.scissor[2] = static_cast<int32_t>(width);
        s.scissor[3] = static_cast<int32_t>(height);
    });
}

void device_get_viewport(CPUContext* ctx) noexcept {
    note_slot(48);
    if (ctx->rdx == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    read_state([&](const StateData& s) {
        copy_out(ctx->rdx, s.viewport, sizeof(s.viewport));
        copy_out(ctx->rdx + 16, &s.viewport_min_z, sizeof(float) * 2);
    });
    ctx->rax = kS_OK;
}

void device_set_scissor_rect(CPUContext* ctx) noexcept {
    note_slot(75);
    if (ctx->rdx == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    apply_state([&](StateData& s) { copy_in(ctx->rdx, s.scissor, sizeof(s.scissor)); });
    ctx->rax = kS_OK;
}

void device_get_scissor_rect(CPUContext* ctx) noexcept {
    note_slot(76);
    if (ctx->rdx == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    read_state([&](const StateData& s) { copy_out(ctx->rdx, s.scissor, sizeof(s.scissor)); });
    ctx->rax = kS_OK;
}

// ---- material, lights, clip planes --------------------------------------

void device_set_material(CPUContext* ctx) noexcept {
    note_slot(49);
    if (ctx->rdx == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    apply_state([&](StateData& s) { copy_in(ctx->rdx, s.material, kMaterialBytes); });
    ctx->rax = kS_OK;
}

void device_get_material(CPUContext* ctx) noexcept {
    note_slot(50);
    if (ctx->rdx == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    read_state([&](const StateData& s) { copy_out(ctx->rdx, s.material, kMaterialBytes); });
    ctx->rax = kS_OK;
}

void device_set_light(CPUContext* ctx) noexcept {
    note_slot(51);
    const uint32_t index = static_cast<uint32_t>(ctx->rdx);
    if (index >= kLightCount || ctx->r8 == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    apply_state([&](StateData& s) {
        copy_in(ctx->r8, &s.lights[index * kLightBytes], kLightBytes);
        if (index + 1 > s.light_high_water) {
            s.light_high_water = index + 1;
        }
    });
    ctx->rax = kS_OK;
}

void device_get_light(CPUContext* ctx) noexcept {
    note_slot(52);
    const uint32_t index = static_cast<uint32_t>(ctx->rdx);
    if (index >= kLightCount || ctx->r8 == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    read_state([&](const StateData& s) {
        copy_out(ctx->r8, &s.lights[index * kLightBytes], kLightBytes);
    });
    ctx->rax = kS_OK;
}

void device_light_enable(CPUContext* ctx) noexcept {
    note_slot(53);
    const uint32_t index = static_cast<uint32_t>(ctx->rdx);
    if (index >= kLightCount) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    const uint8_t enable = (ctx->r8 != 0) ? 1 : 0;
    apply_state([&](StateData& s) {
        s.light_enabled[index] = enable;
        if (enable != 0 && index + 1 > s.light_high_water) {
            s.light_high_water = index + 1;
        }
    });
    ctx->rax = kS_OK;
}

void device_get_light_enable(CPUContext* ctx) noexcept {
    note_slot(54);
    const uint32_t index = static_cast<uint32_t>(ctx->rdx);
    if (index >= kLightCount || ctx->r8 == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    read_state([&](const StateData& s) {
        mem_write<uint32_t>(ctx->r8, s.light_enabled[index] ? 1U : 0U);
    });
    ctx->rax = kS_OK;
}

void device_set_clip_plane(CPUContext* ctx) noexcept {
    note_slot(55);
    const uint32_t index = static_cast<uint32_t>(ctx->rdx);
    if (index >= kClipPlaneCount || ctx->r8 == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    apply_state([&](StateData& s) { copy_in(ctx->r8, &s.clip_planes[index * 4], sizeof(float) * 4); });
    ctx->rax = kS_OK;
}

void device_get_clip_plane(CPUContext* ctx) noexcept {
    note_slot(56);
    const uint32_t index = static_cast<uint32_t>(ctx->rdx);
    if (index >= kClipPlaneCount || ctx->r8 == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    read_state([&](const StateData& s) {
        copy_out(ctx->r8, &s.clip_planes[index * 4], sizeof(float) * 4);
    });
    ctx->rax = kS_OK;
}

// ---- render state, clip status ------------------------------------------

void device_set_render_state(CPUContext* ctx) noexcept {
    note_slot(57);
    const uint32_t which = static_cast<uint32_t>(ctx->rdx);
    if (which >= kRenderStateCount) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    const uint32_t value = static_cast<uint32_t>(ctx->r8);
    apply_state([&](StateData& s) { s.render_state[which] = value; });
    ctx->rax = kS_OK;
}

void device_get_render_state(CPUContext* ctx) noexcept {
    note_slot(58);
    const uint32_t which = static_cast<uint32_t>(ctx->rdx);
    if (which >= kRenderStateCount || ctx->r8 == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    read_state([&](const StateData& s) { mem_write<uint32_t>(ctx->r8, s.render_state[which]); });
    ctx->rax = kS_OK;
}

void device_set_clip_status(CPUContext* ctx) noexcept {
    note_slot(62);
    if (ctx->rdx == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    const uint32_t values[2] = {mem_read<uint32_t>(ctx->rdx), mem_read<uint32_t>(ctx->rdx + 4)};
    apply_state([&](StateData& s) {
        s.clip_union = values[0];
        s.clip_intersection = values[1];
    });
    ctx->rax = kS_OK;
}

void device_get_clip_status(CPUContext* ctx) noexcept {
    note_slot(63);
    if (ctx->rdx == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    read_state([&](const StateData& s) {
        mem_write<uint32_t>(ctx->rdx + 0, s.clip_union);
        mem_write<uint32_t>(ctx->rdx + 4, s.clip_intersection);
    });
    ctx->rax = kS_OK;
}

// ---- textures, texture stage state, sampler state -----------------------

void device_set_texture(CPUContext* ctx) noexcept {
    note_slot(65);
    const int slot = tex_slot(ctx->rdx);
    if (slot < 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    const uint64_t texture = ctx->r8;  // guest pointer only; no ref count is taken here
    apply_state([&](StateData& s) { s.textures[slot] = texture; });
    ctx->rax = kS_OK;
}

void device_get_texture(CPUContext* ctx) noexcept {
    note_slot(64);
    const int slot = tex_slot(ctx->rdx);
    if (slot < 0 || ctx->r8 == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    read_state([&](const StateData& s) {
        mem_write<uint64_t>(ctx->r8, s.textures[slot]);
    });
    ctx->rax = kS_OK;
}

void device_set_texture_stage_state(CPUContext* ctx) noexcept {
    note_slot(67);
    const uint32_t stage = static_cast<uint32_t>(ctx->rdx);
    const uint32_t type = static_cast<uint32_t>(ctx->r8);
    if (stage >= kTexStageStages || type < 1 || type >= kTexStageTypes) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    const uint32_t value = static_cast<uint32_t>(ctx->r9);
    apply_state([&](StateData& s) { s.tex_stage_state[stage][type] = value; });
    ctx->rax = kS_OK;
}

void device_get_texture_stage_state(CPUContext* ctx) noexcept {
    note_slot(66);
    const uint32_t stage = static_cast<uint32_t>(ctx->rdx);
    const uint32_t type = static_cast<uint32_t>(ctx->r8);
    if (stage >= kTexStageStages || type < 1 || type >= kTexStageTypes || ctx->r9 == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    read_state([&](const StateData& s) {
        mem_write<uint32_t>(ctx->r9, s.tex_stage_state[stage][type]);
    });
    ctx->rax = kS_OK;
}

void device_set_sampler_state(CPUContext* ctx) noexcept {
    note_slot(69);
    const int slot = sampler_slot(ctx->rdx);
    const uint32_t type = static_cast<uint32_t>(ctx->r8);
    if (slot < 0 || type < 1 || type >= kSamplerTypes) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    const uint32_t value = static_cast<uint32_t>(ctx->r9);
    apply_state([&](StateData& s) { s.sampler_state[slot][type] = value; });
    ctx->rax = kS_OK;
}

void device_get_sampler_state(CPUContext* ctx) noexcept {
    note_slot(68);
    const int slot = sampler_slot(ctx->rdx);
    const uint32_t type = static_cast<uint32_t>(ctx->r8);
    if (slot < 0 || type < 1 || type >= kSamplerTypes || ctx->r9 == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    read_state([&](const StateData& s) {
        mem_write<uint32_t>(ctx->r9, s.sampler_state[slot][type]);
    });
    ctx->rax = kS_OK;
}

void device_validate_device(CPUContext* ctx) noexcept {
    note_slot(70);
    if (ctx->rdx != 0) {
        mem_write<uint32_t>(ctx->rdx, 1);  // one pass: every state combination is accepted
    }
    ctx->rax = kS_OK;
}

// ---- software vertex processing, NPatch ---------------------------------

void device_set_software_vertex_processing(CPUContext* ctx) noexcept {
    note_slot(77);
    const uint32_t on = (ctx->rdx != 0) ? 1U : 0U;
    apply_state([&](StateData& s) { s.software_vertex_processing = on; });
    ctx->rax = kS_OK;
}

void device_get_software_vertex_processing(CPUContext* ctx) noexcept {
    note_slot(78);
    read_state([&](const StateData& s) {
        ctx->rax = s.software_vertex_processing ? 1U : 0U;  // BOOL, not an HRESULT
    });
}

// SetNPatchMode(this, FLOAT nSegments): the float arrives in xmm1.
void device_set_npatch_mode(CPUContext* ctx) noexcept {
    note_slot(79);
    const float segments = ctx->xmm[1].f32[0];  // Win64: rcx=this, float arg1 in xmm1
    apply_state([&](StateData& s) { s.npatch_mode = segments; });
    ctx->rax = kS_OK;
}

void device_get_npatch_mode(CPUContext* ctx) noexcept {
    note_slot(80);
    read_state([&](const StateData& s) { ctx->xmm[0].f32[0] = s.npatch_mode; });
}

// ---- vertex declaration, FVF, shaders -----------------------------------

void device_set_vertex_declaration(CPUContext* ctx) noexcept {
    note_slot(87);
    const uint64_t decl = ctx->rdx;
    apply_state([&](StateData& s) { s.vertex_declaration = decl; });
    ctx->rax = kS_OK;
}

void device_get_vertex_declaration(CPUContext* ctx) noexcept {
    note_slot(88);
    if (ctx->rdx == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    read_state([&](const StateData& s) { mem_write<uint64_t>(ctx->rdx, s.vertex_declaration); });
    ctx->rax = kS_OK;
}

void device_set_fvf(CPUContext* ctx) noexcept {
    note_slot(89);
    const uint32_t fvf = static_cast<uint32_t>(ctx->rdx);
    apply_state([&](StateData& s) { s.fvf = fvf; });
    ctx->rax = kS_OK;
}

void device_get_fvf(CPUContext* ctx) noexcept {
    note_slot(90);
    if (ctx->rdx == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    read_state([&](const StateData& s) { mem_write<uint32_t>(ctx->rdx, s.fvf); });
    ctx->rax = kS_OK;
}

void device_set_vertex_shader(CPUContext* ctx) noexcept {
    note_slot(92);
    const uint64_t shader = ctx->rdx;
    apply_state([&](StateData& s) { s.vertex_shader = shader; });
    ctx->rax = kS_OK;
}

void device_get_vertex_shader(CPUContext* ctx) noexcept {
    note_slot(93);
    if (ctx->rdx == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    read_state([&](const StateData& s) { mem_write<uint64_t>(ctx->rdx, s.vertex_shader); });
    ctx->rax = kS_OK;
}

void device_set_pixel_shader(CPUContext* ctx) noexcept {
    note_slot(107);
    const uint64_t shader = ctx->rdx;
    apply_state([&](StateData& s) { s.pixel_shader = shader; });
    ctx->rax = kS_OK;
}

void device_get_pixel_shader(CPUContext* ctx) noexcept {
    note_slot(108);
    if (ctx->rdx == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    read_state([&](const StateData& s) { mem_write<uint64_t>(ctx->rdx, s.pixel_shader); });
    ctx->rax = kS_OK;
}

// ---- shader constants ---------------------------------------------------
// SetVertexShaderConstantF(this, StartRegister, pConstantData, Vector4fCount)
// rdx = start, r8 = data, r9 = count.

void device_set_vertex_shader_constant_f(CPUContext* ctx) noexcept {
    note_slot(94);
    const uint32_t start = static_cast<uint32_t>(ctx->rdx);
    const uint32_t count = static_cast<uint32_t>(ctx->r9);
    if (ctx->r8 == 0 || start + count > kVsFloatCount) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    apply_state([&](StateData& s) { copy_in(ctx->r8, &s.vs_float[start * 4], count * 16ULL); });
    g_vs_const_generation.fetch_add(1, std::memory_order_relaxed);
    ctx->rax = kS_OK;
}

void device_get_vertex_shader_constant_f(CPUContext* ctx) noexcept {
    note_slot(95);
    const uint32_t start = static_cast<uint32_t>(ctx->rdx);
    const uint32_t count = static_cast<uint32_t>(ctx->r9);
    if (ctx->r8 == 0 || start + count > kVsFloatCount) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    read_state([&](const StateData& s) { copy_out(ctx->r8, &s.vs_float[start * 4], count * 16ULL); });
    ctx->rax = kS_OK;
}

void device_set_vertex_shader_constant_i(CPUContext* ctx) noexcept {
    note_slot(96);
    const uint32_t start = static_cast<uint32_t>(ctx->rdx);
    const uint32_t count = static_cast<uint32_t>(ctx->r9);
    if (ctx->r8 == 0 || start + count > kShaderIntCount) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    apply_state([&](StateData& s) { copy_in(ctx->r8, &s.vs_int[start * 4], count * 16ULL); });
    g_vs_const_generation.fetch_add(1, std::memory_order_relaxed);
    ctx->rax = kS_OK;
}

void device_get_vertex_shader_constant_i(CPUContext* ctx) noexcept {
    note_slot(97);
    const uint32_t start = static_cast<uint32_t>(ctx->rdx);
    const uint32_t count = static_cast<uint32_t>(ctx->r9);
    if (ctx->r8 == 0 || start + count > kShaderIntCount) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    read_state([&](const StateData& s) { copy_out(ctx->r8, &s.vs_int[start * 4], count * 16ULL); });
    ctx->rax = kS_OK;
}

void device_set_vertex_shader_constant_b(CPUContext* ctx) noexcept {
    note_slot(98);
    const uint32_t start = static_cast<uint32_t>(ctx->rdx);
    const uint32_t count = static_cast<uint32_t>(ctx->r9);
    if (ctx->r8 == 0 || start + count > kShaderBoolCount) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    apply_state([&](StateData& s) { copy_in(ctx->r8, &s.vs_bool[start], count * 4ULL); });
    g_vs_const_generation.fetch_add(1, std::memory_order_relaxed);
    ctx->rax = kS_OK;
}

void device_get_vertex_shader_constant_b(CPUContext* ctx) noexcept {
    note_slot(99);
    const uint32_t start = static_cast<uint32_t>(ctx->rdx);
    const uint32_t count = static_cast<uint32_t>(ctx->r9);
    if (ctx->r8 == 0 || start + count > kShaderBoolCount) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    read_state([&](const StateData& s) { copy_out(ctx->r8, &s.vs_bool[start], count * 4ULL); });
    ctx->rax = kS_OK;
}

void device_set_pixel_shader_constant_f(CPUContext* ctx) noexcept {
    note_slot(109);
    const uint32_t start = static_cast<uint32_t>(ctx->rdx);
    const uint32_t count = static_cast<uint32_t>(ctx->r9);
    if (ctx->r8 == 0 || start + count > kPsFloatCount) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    apply_state([&](StateData& s) { copy_in(ctx->r8, &s.ps_float[start * 4], count * 16ULL); });
    g_ps_const_generation.fetch_add(1, std::memory_order_relaxed);
    ctx->rax = kS_OK;
}

void device_get_pixel_shader_constant_f(CPUContext* ctx) noexcept {
    note_slot(110);
    const uint32_t start = static_cast<uint32_t>(ctx->rdx);
    const uint32_t count = static_cast<uint32_t>(ctx->r9);
    if (ctx->r8 == 0 || start + count > kPsFloatCount) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    read_state([&](const StateData& s) { copy_out(ctx->r8, &s.ps_float[start * 4], count * 16ULL); });
    ctx->rax = kS_OK;
}

void device_set_pixel_shader_constant_i(CPUContext* ctx) noexcept {
    note_slot(111);
    const uint32_t start = static_cast<uint32_t>(ctx->rdx);
    const uint32_t count = static_cast<uint32_t>(ctx->r9);
    if (ctx->r8 == 0 || start + count > kShaderIntCount) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    apply_state([&](StateData& s) { copy_in(ctx->r8, &s.ps_int[start * 4], count * 16ULL); });
    g_ps_const_generation.fetch_add(1, std::memory_order_relaxed);
    ctx->rax = kS_OK;
}

void device_get_pixel_shader_constant_i(CPUContext* ctx) noexcept {
    note_slot(112);
    const uint32_t start = static_cast<uint32_t>(ctx->rdx);
    const uint32_t count = static_cast<uint32_t>(ctx->r9);
    if (ctx->r8 == 0 || start + count > kShaderIntCount) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    read_state([&](const StateData& s) { copy_out(ctx->r8, &s.ps_int[start * 4], count * 16ULL); });
    ctx->rax = kS_OK;
}

void device_set_pixel_shader_constant_b(CPUContext* ctx) noexcept {
    note_slot(113);
    const uint32_t start = static_cast<uint32_t>(ctx->rdx);
    const uint32_t count = static_cast<uint32_t>(ctx->r9);
    if (ctx->r8 == 0 || start + count > kShaderBoolCount) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    apply_state([&](StateData& s) { copy_in(ctx->r8, &s.ps_bool[start], count * 4ULL); });
    g_ps_const_generation.fetch_add(1, std::memory_order_relaxed);
    ctx->rax = kS_OK;
}

void device_get_pixel_shader_constant_b(CPUContext* ctx) noexcept {
    note_slot(114);
    const uint32_t start = static_cast<uint32_t>(ctx->rdx);
    const uint32_t count = static_cast<uint32_t>(ctx->r9);
    if (ctx->r8 == 0 || start + count > kShaderBoolCount) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    read_state([&](const StateData& s) { copy_out(ctx->r8, &s.ps_bool[start], count * 4ULL); });
    ctx->rax = kS_OK;
}

// ---- streams and indices ------------------------------------------------
// SetStreamSource(this, StreamNumber, pStreamData, OffsetInBytes, Stride)

void device_set_stream_source(CPUContext* ctx) noexcept {
    note_slot(100);
    const uint32_t stream = static_cast<uint32_t>(ctx->rdx);
    if (stream >= kStreamCount) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    StreamSource src;
    src.buffer = ctx->r8;
    src.offset = static_cast<uint32_t>(ctx->r9);
    src.stride = static_cast<uint32_t>(stack_arg(ctx, 0));  // Stride is argument 4
    apply_state([&](StateData& s) { s.streams[stream] = src; });
    ctx->rax = kS_OK;
}

void device_get_stream_source(CPUContext* ctx) noexcept {
    note_slot(101);
    const uint32_t stream = static_cast<uint32_t>(ctx->rdx);
    if (stream >= kStreamCount) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    const uint64_t pp_buffer = ctx->r8;
    const uint64_t p_offset = ctx->r9;
    const uint64_t p_stride = stack_arg(ctx, 0);
    if (pp_buffer == 0 || p_offset == 0 || p_stride == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    read_state([&](const StateData& s) {
        mem_write<uint64_t>(pp_buffer, s.streams[stream].buffer);
        mem_write<uint32_t>(p_offset, s.streams[stream].offset);
        mem_write<uint32_t>(p_stride, s.streams[stream].stride);
    });
    ctx->rax = kS_OK;
}

void device_set_stream_source_freq(CPUContext* ctx) noexcept {
    note_slot(102);
    const uint32_t stream = static_cast<uint32_t>(ctx->rdx);
    if (stream >= kStreamCount) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    const uint32_t setting = static_cast<uint32_t>(ctx->r8);
    apply_state([&](StateData& s) { s.stream_freq[stream] = setting; });
    ctx->rax = kS_OK;
}

void device_get_stream_source_freq(CPUContext* ctx) noexcept {
    note_slot(103);
    const uint32_t stream = static_cast<uint32_t>(ctx->rdx);
    if (stream >= kStreamCount || ctx->r8 == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    read_state([&](const StateData& s) { mem_write<uint32_t>(ctx->r8, s.stream_freq[stream]); });
    ctx->rax = kS_OK;
}

void device_set_indices(CPUContext* ctx) noexcept {
    note_slot(104);
    const uint64_t buffer = ctx->rdx;
    apply_state([&](StateData& s) { s.index_buffer = buffer; });
    ctx->rax = kS_OK;
}

void device_get_indices(CPUContext* ctx) noexcept {
    note_slot(105);
    if (ctx->rdx == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    read_state([&](const StateData& s) { mem_write<uint64_t>(ctx->rdx, s.index_buffer); });
    ctx->rax = kS_OK;
}

// ---- state blocks -------------------------------------------------------

namespace {

void state_block_query_interface(CPUContext* ctx) noexcept {
    if (ctx->r8 != 0) {
        mem_write<uint64_t>(ctx->r8, ctx->rcx);
    }
    ctx->rax = kS_OK;
}

void state_block_add_ref(CPUContext* ctx) noexcept {
    auto* sb = state_block_from(ctx->rcx);
    ctx->rax = (sb != nullptr) ? ++sb->ref : 1;
}

void state_block_release(CPUContext* ctx) noexcept {
    auto* sb = state_block_from(ctx->rcx);
    ctx->rax = (sb != nullptr && sb->ref > 0) ? --sb->ref : 0;
}

void state_block_unknown(CPUContext* ctx) noexcept { ctx->rax = kS_OK; }

const Vtable* state_block_vtable() noexcept {
    static const Vtable table = []() {
        Vtable v{};
        for (auto& m : v.methods) m = state_method<&state_block_unknown>();
        v.methods[0] = state_method<&state_block_query_interface>();
        v.methods[1] = state_method<&state_block_add_ref>();
        v.methods[2] = state_method<&state_block_release>();
        v.methods[3] = state_method<&state_block_get_device>();
        v.methods[4] = state_method<&state_block_capture>();
        v.methods[5] = state_method<&state_block_apply>();
        return v;
    }();
    return &table;
}

}  // namespace

void state_block_get_device(CPUContext* ctx) noexcept {
    auto* sb = state_block_from(ctx->rcx);
    if (ctx->rdx != 0) {
        mem_write<uint64_t>(ctx->rdx, (sb != nullptr) ? sb->device_va : 0ULL);
    }
    ctx->rax = kS_OK;
}

void state_block_capture(CPUContext* ctx) noexcept {
    auto* sb = state_block_from(ctx->rcx);
    if (sb == nullptr) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    DeviceState& ds = state();
    std::lock_guard<std::mutex> guard(ds.lock);
    const uint32_t sections = (sb->type == kD3DSBT_VERTEXSTATE)
                                  ? kSecVertex
                                  : (sb->type == kD3DSBT_PIXELSTATE) ? kSecPixel : (kSecVertex | kSecPixel | kSecCommon);
    capture_into(sb->captured, ds.data, sections);
    ctx->rax = kS_OK;
}

void state_block_apply(CPUContext* ctx) noexcept {
    auto* sb = state_block_from(ctx->rcx);
    if (sb == nullptr) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    DeviceState& ds = state();
    std::lock_guard<std::mutex> guard(ds.lock);
    const uint32_t sections = (sb->type == kD3DSBT_VERTEXSTATE)
                                  ? kSecVertex
                                  : (sb->type == kD3DSBT_PIXELSTATE) ? kSecPixel : (kSecVertex | kSecPixel | kSecCommon);
    capture_into(ds.data, sb->captured, sections);
    // Restored constants may differ from the live ones, so the recorder's
    // generations must move forward.
    if ((sections & kSecVertex) != 0) {
        g_vs_const_generation.fetch_add(1, std::memory_order_relaxed);
    }
    if ((sections & kSecPixel) != 0) {
        g_ps_const_generation.fetch_add(1, std::memory_order_relaxed);
    }
    ctx->rax = kS_OK;
}

// CreateStateBlock(this, Type, ppStateBlock): rdx = type, r8 = out pointer.
void device_create_state_block(CPUContext* ctx) noexcept {
    note_slot(59);
    const uint32_t type = static_cast<uint32_t>(ctx->rdx);
    if (type < 1 || type > 3 || ctx->r8 == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    StateBlock* sb = new_state_block(type, ctx->rcx);
    {
        DeviceState& ds = state();
        std::lock_guard<std::mutex> guard(ds.lock);
        const uint32_t sections = (type == kD3DSBT_VERTEXSTATE)
                                      ? kSecVertex
                                      : (type == kD3DSBT_PIXELSTATE) ? kSecPixel : (kSecVertex | kSecPixel | kSecCommon);
        capture_into(sb->captured, ds.data, sections);
    }
    mem_write<uint64_t>(ctx->r8, reinterpret_cast<uint64_t>(sb));
    ctx->rax = kS_OK;
}

void device_begin_state_block(CPUContext* ctx) noexcept {
    note_slot(60);
    StateBlock* sb = new_state_block(kD3DSBT_ALL, ctx->rcx);
    sb->recording = 1;
    DeviceState& ds = state();
    {
        std::lock_guard<std::mutex> guard(ds.lock);
        capture_into(sb->captured, ds.data, kSecVertex | kSecPixel | kSecCommon);
        ds.recording = sb;
    }
    ctx->rax = kS_OK;
}

// EndStateBlock(this, ppStateBlock): rdx = out pointer.
void device_end_state_block(CPUContext* ctx) noexcept {
    note_slot(61);
    DeviceState& ds = state();
    StateBlock* sb = nullptr;
    {
        std::lock_guard<std::mutex> guard(ds.lock);
        sb = ds.recording;
        ds.recording = nullptr;
    }
    if (sb == nullptr) {
        sb = new_state_block(kD3DSBT_ALL, ctx->rcx);  // End without Begin: an empty block
    }
    sb->recording = 0;
    if (ctx->rdx != 0) {
        mem_write<uint64_t>(ctx->rdx, reinterpret_cast<uint64_t>(sb));
    }
    ctx->rax = kS_OK;
}

// ---- read-only snapshot for the draw recorder ---------------------------
// D3DRS indices used here: they are the header values, not slot numbers.
namespace {
constexpr uint32_t kRsZEnable = 7;
constexpr uint32_t kRsFillMode = 8;
constexpr uint32_t kRsZWriteEnable = 14;
constexpr uint32_t kRsAlphaTestEnable = 15;
constexpr uint32_t kRsSrcBlend = 19;
constexpr uint32_t kRsDestBlend = 20;
constexpr uint32_t kRsCullMode = 22;
constexpr uint32_t kRsZFunc = 23;
constexpr uint32_t kRsAlphaRef = 24;
constexpr uint32_t kRsAlphaFunc = 25;
constexpr uint32_t kRsAlphaBlendEnable = 27;
constexpr uint32_t kRsStencilEnable = 52;
constexpr uint32_t kRsStencilFail = 53;
constexpr uint32_t kRsStencilZFail = 54;
constexpr uint32_t kRsStencilPass = 55;
constexpr uint32_t kRsStencilFunc = 56;
constexpr uint32_t kRsStencilRef = 57;
constexpr uint32_t kRsStencilMask = 58;
constexpr uint32_t kRsStencilWriteMask = 59;
constexpr uint32_t kRsColorWriteEnable = 168;
constexpr uint32_t kRsBlendOp = 171;
constexpr uint32_t kRsScissorTestEnable = 174;
constexpr uint32_t kRsSrgbWriteEnable = 194;

// Sampler state types (D3DSAMP_*).
constexpr uint32_t kSampAddressU = 1;
constexpr uint32_t kSampAddressV = 2;
constexpr uint32_t kSampAddressW = 3;
constexpr uint32_t kSampMagFilter = 5;
constexpr uint32_t kSampMinFilter = 6;
constexpr uint32_t kSampMipFilter = 7;
constexpr uint32_t kSampMaxAnisotropy = 10;
constexpr uint32_t kSampSrgbTexture = 11;
}  // namespace

void device_copy_constants(bool pixel, uint32_t float_count, float* f_out, int32_t* i_out,
                           uint32_t* b_out) noexcept {
    read_state([&](const StateData& s) {
        const uint32_t cap = pixel ? kPsFloatCount : kVsFloatCount;
        const uint32_t n = float_count < cap ? float_count : cap;
        if (f_out != nullptr && n != 0) {
            std::memcpy(f_out, pixel ? s.ps_float : s.vs_float, static_cast<size_t>(n) * 16);
        }
        if (i_out != nullptr) {
            std::memcpy(i_out, pixel ? s.ps_int : s.vs_int, sizeof(int32_t) * 4 * kShaderIntCount);
        }
        if (b_out != nullptr) {
            std::memcpy(b_out, pixel ? s.ps_bool : s.vs_bool, sizeof(uint32_t) * kShaderBoolCount);
        }
    });
}

bool device_draw_state(DrawDeviceState* out) noexcept {
    if (out == nullptr) {
        return false;
    }
    read_state([&](const StateData& s) {
        out->vertex_declaration = s.vertex_declaration;
        out->vertex_shader = s.vertex_shader;
        out->pixel_shader = s.pixel_shader;
        out->index_buffer = s.index_buffer;
        out->fvf = s.fvf;
        for (uint32_t i = 0; i < kDrawSnapshotTextures; ++i) {
            out->textures[i] = s.textures[i];
            out->streams[i].buffer = s.streams[i].buffer;
            out->streams[i].offset = s.streams[i].offset;
            out->streams[i].stride = s.streams[i].stride;
            out->sampler[i][0] = s.sampler_state[i][kSampAddressU];
            out->sampler[i][1] = s.sampler_state[i][kSampAddressV];
            out->sampler[i][2] = s.sampler_state[i][kSampAddressW];
            out->sampler[i][3] = s.sampler_state[i][kSampMagFilter];
            out->sampler[i][4] = s.sampler_state[i][kSampMinFilter];
            out->sampler[i][5] = s.sampler_state[i][kSampMipFilter];
            out->sampler[i][6] = s.sampler_state[i][kSampMaxAnisotropy];
            out->sampler[i][7] = s.sampler_state[i][kSampSrgbTexture];
        }
        out->zenable = s.render_state[kRsZEnable];
        out->zwrite_enable = s.render_state[kRsZWriteEnable];
        out->zfunc = s.render_state[kRsZFunc];
        out->cull_mode = s.render_state[kRsCullMode];
        out->alpha_blend_enable = s.render_state[kRsAlphaBlendEnable];
        out->src_blend = s.render_state[kRsSrcBlend];
        out->dest_blend = s.render_state[kRsDestBlend];
        out->blend_op = s.render_state[kRsBlendOp];
        out->alpha_test_enable = s.render_state[kRsAlphaTestEnable];
        out->alpha_ref = s.render_state[kRsAlphaRef];
        out->alpha_func = s.render_state[kRsAlphaFunc];
        out->color_write_enable = s.render_state[kRsColorWriteEnable];
        out->fill_mode = s.render_state[kRsFillMode];
        out->srgb_write_enable = s.render_state[kRsSrgbWriteEnable];
        out->stencil_enable = s.render_state[kRsStencilEnable];
        out->stencil_fail = s.render_state[kRsStencilFail];
        out->stencil_zfail = s.render_state[kRsStencilZFail];
        out->stencil_pass = s.render_state[kRsStencilPass];
        out->stencil_func = s.render_state[kRsStencilFunc];
        out->stencil_ref = s.render_state[kRsStencilRef];
        out->stencil_mask = s.render_state[kRsStencilMask];
        out->stencil_write_mask = s.render_state[kRsStencilWriteMask];
        out->scissor_test_enable = s.render_state[kRsScissorTestEnable];
        out->two_sided_stencil = s.render_state[185];
        out->ccw_stencil_fail = s.render_state[186];
        out->ccw_stencil_zfail = s.render_state[187];
        out->ccw_stencil_pass = s.render_state[188];
        out->ccw_stencil_func = s.render_state[189];
        out->separate_alpha_enable = s.render_state[206];
        out->src_blend_alpha = s.render_state[207];
        out->dest_blend_alpha = s.render_state[208];
        out->blend_op_alpha = s.render_state[209];
        out->depth_bias = s.render_state[195];
        out->slope_scale_bias = s.render_state[175];
        for (uint32_t i = 0; i < kDrawSnapshotStreams; ++i) {
            out->stream_freq[i] = s.stream_freq[i];
        }
        for (uint32_t i = 0; i < 4; ++i) {
            const uint32_t slot = kMaxTexStages + i;
            out->vs_textures[i] = s.textures[slot];
            out->vs_sampler[i][0] = s.sampler_state[slot][kSampAddressU];
            out->vs_sampler[i][1] = s.sampler_state[slot][kSampAddressV];
            out->vs_sampler[i][2] = s.sampler_state[slot][kSampAddressW];
            out->vs_sampler[i][3] = s.sampler_state[slot][kSampMagFilter];
            out->vs_sampler[i][4] = s.sampler_state[slot][kSampMinFilter];
            out->vs_sampler[i][5] = s.sampler_state[slot][kSampMipFilter];
            out->vs_sampler[i][6] = s.sampler_state[slot][kSampMaxAnisotropy];
            out->vs_sampler[i][7] = s.sampler_state[slot][kSampSrgbTexture];
        }
        for (uint32_t i = 0; i < 4; ++i) {
            out->viewport[i] = s.viewport[i];
            out->scissor[i] = s.scissor[i];
        }
        out->viewport_min_z = s.viewport_min_z;
        out->viewport_max_z = s.viewport_max_z;
        out->vs_const_generation = g_vs_const_generation.load(std::memory_order_relaxed);
        out->ps_const_generation = g_ps_const_generation.load(std::memory_order_relaxed);
    });
    return true;
}

}  // namespace outlast::shims::d3d9

extern "C" void outlast_dump_d3d_state_calls() noexcept {
    using outlast::shims::trace_shim_msg;
    using namespace outlast::shims::d3d9;
    std::string line;
    for (size_t i = 0; i < 128; ++i) {
        const uint32_t n = g_slot_calls[i].load(std::memory_order_relaxed);
        if (n != 0) {
            line += " " + std::to_string(i) + "=" + std::to_string(n);
        }
    }
    trace_shim_msg("D3DSTATE", line.empty() ? "(no state calls)" : line);
}
