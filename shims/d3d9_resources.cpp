// Real Direct3D9 resource objects backed by host memory.
//
// Every object is a host struct whose first member is the vtable pointer, so the
// guest reads [object + 0] as usual. Objects are handed out as guest pointers
// (host addresses pass through mem_translate), and Linux heap memory is regular
// process memory, so the renderer can read the texel and vertex data later.
//
// Lock returns a pointer into a real buffer. Nothing is copied back on Unlock.

#include "d3d9_resources.h"

#include "d3d9_state.h"
#include "shim_registry.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace outlast::shims::d3d9res {

namespace {

constexpr uint32_t kS_OK = 0;
constexpr uint32_t kD3DERR_INVALIDCALL = 0x8876086Cu;
constexpr uint32_t kD3DERR_OUTOFVIDEOMEMORY = 0x8876017Cu;
constexpr uint32_t kD3DERR_NOTFOUND = 0x8876086Au;
constexpr uint32_t kD3DERR_MOREDATA = 0x88760869u;

constexpr uint32_t kMaxLevels = 16;
constexpr uint32_t kMaxFaces = 6;
constexpr uint32_t kMaxEdge = 16384;
constexpr uint64_t kMaxBytes = 256ull << 20;      // 256 MiB per object
constexpr uint64_t kMaxPrivateData = 1ull << 20;  // 1 MiB per private-data blob
constexpr uint64_t kMaxShaderBytes = 1ull << 20;  // 1 MiB of shader bytecode
constexpr uint32_t kMaxElements = 64;             // D3DVERTEXELEMENT9 entries

constexpr uint32_t kSlotCount = 48;  // device slots 0..40 are counted

// ---- small helpers --------------------------------------------------------

uint64_t stack_arg(CPUContext* ctx, uint32_t index) noexcept {
    if (ctx->rsp == 0) {
        return 0;
    }
    return mem_read<uint64_t>(ctx->rsp + 0x28 + 8ULL * index);
}

void write_u64(uint64_t va, uint64_t value) noexcept {
    if (va != 0) {
        mem_write<uint64_t>(va, value);
    }
}

uint32_t full_levels(uint32_t w, uint32_t h, uint32_t d) noexcept {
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
    return (v != 0) ? v : 1;
}

// ---- per-slot counters ----------------------------------------------------

std::atomic<uint32_t> g_calls[kSlotCount];
std::atomic<uint64_t> g_total_calls{0};
std::atomic<uint32_t> g_created[11];
std::atomic<uint64_t> g_bytes{0};

void bump(uint32_t slot) noexcept {
    if (slot < kSlotCount) {
        g_calls[slot].fetch_add(1, std::memory_order_relaxed);
    }
    g_total_calls.fetch_add(1, std::memory_order_relaxed);
}

int g_format_logged = 0;

}  // namespace

// ---- format table ---------------------------------------------------------

FormatInfo format_info(uint32_t format) noexcept {
    switch (format) {
        // 4x4 block compressed
        case 0x31545844u:  // DXT1
        case 0x31495441u:  // ATI1
            return {8, 4, 4};
        case 0x32545844u:  // DXT2
        case 0x33545844u:  // DXT3
        case 0x34545844u:  // DXT4
        case 0x35545844u:  // DXT5
        case 0x32495441u:  // ATI2
            return {16, 4, 4};
        // 1 byte per pixel
        case 27:  // R3G3B2
        case 28:  // A8
        case 41:  // P8
        case 50:  // L8
        case 52:  // A4L4
        case 85:  // S8_LOCKABLE
            return {1, 1, 1};
        // 2 bytes per pixel
        case 23:   // R5G6B5
        case 24:   // X1R5G5B5
        case 25:   // A1R5G5B5
        case 26:   // A4R4G4B4
        case 29:   // A8R3G3B2
        case 30:   // X4R4G4B4
        case 40:   // A8P8
        case 51:   // A8L8
        case 60:   // V8U8
        case 61:   // L6V5U5
        case 70:   // D16_LOCKABLE
        case 73:   // D15S1
        case 80:   // D16
        case 81:   // L16
        case 111:  // R16F
        case 0x36314644u:  // 'DF16'
            return {2, 1, 1};
        // 3 bytes per pixel
        case 20:  // R8G8B8
            return {3, 1, 1};
        // 8 bytes per pixel
        case 36:   // A16B16G16R16
        case 110:  // Q16W16V16U16
        case 113:  // A16B16G16R16F
        case 115:  // G32R32F
            return {8, 1, 1};
        // 16 bytes per pixel
        case 116:  // A32B32G32R32F
            return {16, 1, 1};
        // no storage at all
        case 0x4C4C554Eu:  // 'NULL'
            return {0, 1, 1};
        // 4 bytes per pixel
        case 21:           // A8R8G8B8
        case 22:           // X8R8G8B8
        case 31:           // A2B10G10R10
        case 32:           // A8B8G8R8
        case 33:           // X8B8G8R8
        case 34:           // G16R16
        case 35:           // A2R10G10B10
        case 62:           // X8L8V8U8
        case 63:           // Q8W8V8U8
        case 64:           // V16U16
        case 67:           // A2W10V10U10
        case 71:           // D32
        case 75:           // D24S8
        case 77:           // D24X8
        case 79:           // D24X4S4
        case 82:           // D32F_LOCKABLE
        case 83:           // D24FS8
        case 84:           // D32_LOCKABLE
        case 112:          // G16R16F
        case 114:          // R32F
        case 0x5A544E49u:  // 'INTZ'
        case 0x34324644u:  // 'DF24'
        case 0x5A574152u:  // 'RAWZ'
            return {4, 1, 1};
        default:
            break;
    }
    if (__atomic_fetch_add(&g_format_logged, 1, __ATOMIC_RELAXED) < 8) {
        char line[64];
        std::snprintf(line, sizeof(line), "unknown format %u, using 4 bpp", format);
        trace_shim_msg("D3DRES.Format", std::string(line));
    }
    return {4, 1, 1};
}

namespace {

// ---- object storage -------------------------------------------------------

struct Level {
    uint32_t pitch = 0;  // bytes per row (or per block row for DXT)
    uint32_t rows = 0;   // rows (or block rows)
    uint32_t depth = 1;  // slices for volume textures
    uint64_t offset = 0; // byte offset inside the object's data
    uint64_t size = 0;
};

struct Storage {
    void* raw = nullptr;
    uint8_t* base = nullptr;
    uint64_t size = 0;
    ~Storage() { std::free(raw); }
};

struct Vtable {
    uint64_t m[kSlotCount];
};

enum VtKind : uint32_t {
    kVtTexture = 0,
    kVtCube,
    kVtVolumeTexture,
    kVtBuffer,
    kVtSurface,
    kVtVolume,
    kVtShader,
    kVtDeclaration,
    kVtCount
};

uint32_t next_content_version() noexcept {
    static std::atomic<uint32_t> v{1};
    return v.fetch_add(1, std::memory_order_relaxed);
}

struct Resource {
    // Offset 0 must be the vtable pointer: the guest reads [object + 0].
    const Vtable* vtbl = nullptr;
    Kind kind = Kind::Surface;
    std::atomic<uint32_t> ref{1};
    std::mutex mtx;
    uint64_t device = 0;
    uint32_t format = 0;
    uint32_t usage = 0;
    uint32_t pool = 0;
    uint32_t fvf = 0;
    uint32_t width = 1;
    uint32_t height = 1;
    uint32_t depth = 1;
    uint32_t levels = 1;
    uint32_t faces = 1;
    uint32_t block_bytes = 4;
    uint32_t block_w = 1;
    uint32_t block_h = 1;
    std::shared_ptr<Storage> storage;
    uint64_t data_offset = 0;  // offset inside storage for level 0 / face 0
    uint64_t data_size = 0;
    std::vector<Level> lv;     // index face * levels + level
    uint32_t lod = 0;
    uint32_t priority = 0;
    uint32_t autogen = 2;      // D3DTEXF_LINEAR
    bool locked = false;
    bool locked_readonly = false;
    // Content version, unique across all resources and all time. The renderer caches GPU
    // copies by object address; freed addresses are reused, so a per-object counter made a
    // new buffer/texture look identical to the dead one and it drew the old contents.
    std::atomic<uint32_t> dirty{next_content_version()};
    std::atomic<uint32_t> cpu_gen{0};  // bumped by CPU writes to storage (re-upload hint)
    Resource* container = nullptr;
    std::vector<uint8_t> code;  // shader bytecode or declaration elements
    uint64_t hash = 0;
    uint32_t code_version = 0;
    std::unordered_map<uint64_t, std::vector<uint8_t>> priv;  // key = guid lo ^ rot(hi)
};

std::mutex& registry_mutex() noexcept {
    static std::mutex m;
    return m;
}

std::unordered_map<uint64_t, Resource*>& registry() noexcept {
    static std::unordered_map<uint64_t, Resource*> r;
    return r;
}

std::atomic<uint64_t> g_registry_epoch{1};
std::atomic<uint64_t> g_last_device{0};
std::atomic<ReadbackFn> g_readback_hook{nullptr};

struct LookupCacheEntry {
    uint64_t va = 0;
    Resource* r = nullptr;
    uint64_t epoch = 0;
};
thread_local LookupCacheEntry g_lookup_cache[1024];

const Vtable* vtable_for(VtKind kind) noexcept;

Resource* new_object(Kind kind, VtKind vt, uint64_t device) noexcept {
    auto* r = new (std::nothrow) Resource();
    if (r == nullptr) {
        return nullptr;
    }
    if (device != 0) {
        g_last_device.store(device, std::memory_order_relaxed);
    }
    r->vtbl = vtable_for(vt);
    r->kind = kind;
    r->device = device;
    {
        std::lock_guard<std::mutex> lock(registry_mutex());
        registry()[reinterpret_cast<uint64_t>(r)] = r;
        g_registry_epoch.fetch_add(1, std::memory_order_release);
    }
    if (static_cast<uint32_t>(kind) < 11) {
        g_created[static_cast<uint32_t>(kind)].fetch_add(1, std::memory_order_relaxed);
    }
    return r;
}

Resource* find(uint64_t va) noexcept {
    if (va == 0) {
        return nullptr;
    }
    const uint64_t epoch = g_registry_epoch.load(std::memory_order_acquire);
    LookupCacheEntry& ce = g_lookup_cache[((va >> 4) ^ (va >> 14)) & 1023];
    if (ce.va == va && ce.epoch == epoch) {
        return ce.r;
    }
    std::lock_guard<std::mutex> lock(registry_mutex());
    auto it = registry().find(va);
    Resource* r = (it != registry().end()) ? it->second : nullptr;
    ce.va = va;
    ce.r = r;
    ce.epoch = epoch;
    return r;
}

void destroy_object(Resource* r) noexcept {
    if (r == nullptr) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(registry_mutex());
        auto it = registry().find(reinterpret_cast<uint64_t>(r));
        if (it != registry().end()) {
            registry().erase(it);
            g_registry_epoch.fetch_add(1, std::memory_order_release);
        }
    }
    Resource* owner = r->container;
    delete r;
    if (owner != nullptr) {
        // Drop the reference the surface took on its owning texture.
        if (owner->ref.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            destroy_object(owner);
        }
    }
}

// ---- geometry -------------------------------------------------------------

bool layout_levels(Resource& r) noexcept {
    r.lv.clear();
    r.lv.reserve(static_cast<size_t>(r.faces) * r.levels);
    uint64_t offset = 0;
    for (uint32_t face = 0; face < r.faces; ++face) {
        uint32_t w = r.width;
        uint32_t h = r.height;
        uint32_t d = r.depth;
        for (uint32_t level = 0; level < r.levels; ++level) {
            Level L{};
            if (r.block_w > 1 || r.block_h > 1) {
                L.pitch = ((w + r.block_w - 1) / r.block_w) * r.block_bytes;
                L.rows = (h + r.block_h - 1) / r.block_h;
            } else {
                L.pitch = w * r.block_bytes;
                L.rows = h;
            }
            L.depth = d;
            L.offset = offset;
            L.size = static_cast<uint64_t>(L.pitch) * L.rows * L.depth;
            offset += L.size;
            if (offset > kMaxBytes) {
                return false;
            }
            r.lv.push_back(L);
            w = (w > 1) ? w / 2 : 1;
            h = (h > 1) ? h / 2 : 1;
            d = (d > 1) ? d / 2 : 1;
        }
    }
    r.data_size = offset;
    return true;
}

bool alloc_data(Resource& r) noexcept {
    if (r.data_size == 0) {
        return true;
    }
    void* raw = nullptr;
    if (::posix_memalign(&raw, 16, static_cast<size_t>(r.data_size)) != 0 || raw == nullptr) {
        return false;
    }
    std::memset(raw, 0, static_cast<size_t>(r.data_size));
    auto st = std::make_shared<Storage>();
    st->raw = raw;
    st->base = static_cast<uint8_t*>(raw);
    st->size = r.data_size;
    r.storage = std::move(st);
    r.data_offset = 0;
    g_bytes.fetch_add(r.data_size, std::memory_order_relaxed);
    return true;
}

bool setup_geometry(Resource& r, uint32_t w, uint32_t h, uint32_t d, uint32_t levels,
                    uint32_t usage, uint32_t format, uint32_t pool, uint32_t faces) noexcept {
    if (w == 0 || h == 0 || d == 0 || w > kMaxEdge || h > kMaxEdge || d > kMaxEdge) {
        return false;
    }
    if (levels > kMaxLevels) {
        return false;
    }
    const FormatInfo fi = format_info(format);
    r.width = w;
    r.height = h;
    r.depth = d;
    r.faces = (faces != 0) ? faces : 1;
    r.levels = (levels == 0) ? full_levels(w, h, d) : levels;
    r.usage = usage;
    r.format = format;
    r.pool = pool;
    r.block_bytes = fi.bytes_per_block;
    r.block_w = fi.block_w;
    r.block_h = fi.block_h;
    return layout_levels(r);
}

bool in_bounds(const Resource& r, uint64_t off, uint64_t len) noexcept {
    if (!r.storage) {
        return false;
    }
    if (off > r.storage->size) {
        return false;
    }
    if (len > r.storage->size - off) {
        return false;
    }
    return true;
}

struct RectI {
    int32_t left = 0;
    int32_t top = 0;
    int32_t right = 0;
    int32_t bottom = 0;
};

bool read_rect(uint64_t va, uint32_t w, uint32_t h, RectI& out) noexcept {
    if (va == 0) {
        out = {0, 0, static_cast<int32_t>(w), static_cast<int32_t>(h)};
        return true;
    }
    out.left = mem_read<int32_t>(va + 0);
    out.top = mem_read<int32_t>(va + 4);
    out.right = mem_read<int32_t>(va + 8);
    out.bottom = mem_read<int32_t>(va + 12);
    if (out.left < 0 || out.top < 0) {
        return false;
    }
    if (out.right <= out.left || out.bottom <= out.top) {
        return false;
    }
    if (static_cast<uint32_t>(out.right) > w || static_cast<uint32_t>(out.bottom) > h) {
        return false;
    }
    return true;
}

// Byte offset of the locked area inside the object's own data range.
uint64_t rect_offset(const Resource& r, const Level& L, const RectI& rc) noexcept {
    uint64_t column = 0;
    uint64_t row = 0;
    if (r.block_w > 1 || r.block_h > 1) {
        column = static_cast<uint64_t>(static_cast<uint32_t>(rc.left) / r.block_w) * r.block_bytes;
        row = static_cast<uint32_t>(rc.top) / r.block_h;
    } else {
        column = static_cast<uint64_t>(static_cast<uint32_t>(rc.left)) * r.block_bytes;
        row = static_cast<uint32_t>(rc.top);
    }
    return L.offset + row * L.pitch + column;
}

// Copies `rows` rows of `row_bytes` bytes from src[soff] to dst[doff].
bool copy_rows(const Resource& src, uint64_t soff, uint64_t spitch, const Resource& dst,
               uint64_t doff, uint64_t dpitch, uint32_t rows, uint32_t row_bytes) noexcept {
    if (rows == 0 || row_bytes == 0) {
        return true;
    }
    const uint64_t slen = static_cast<uint64_t>(rows - 1) * spitch + row_bytes;
    const uint64_t dlen = static_cast<uint64_t>(rows - 1) * dpitch + row_bytes;
    if (!in_bounds(src, soff, slen) || !in_bounds(dst, doff, dlen)) {
        return false;
    }
    uint8_t* d = dst.storage->base + doff;
    const uint8_t* s = src.storage->base + soff;
    for (uint32_t y = 0; y < rows; ++y) {
        std::memcpy(d + static_cast<uint64_t>(y) * dpitch, s + static_cast<uint64_t>(y) * spitch,
                    row_bytes);
    }
    return true;
}

uint32_t dirty_bump(Resource& r) noexcept {
    const uint32_t d = next_content_version();
    r.dirty.store(d, std::memory_order_relaxed);
    if (r.container != nullptr) {
        // Surface shares texel memory with its texture: use the container as the
        // single cpu_gen source of truth so get_texture and get_target agree.
        r.container->cpu_gen.fetch_add(1, std::memory_order_relaxed);
        r.container->dirty.store(next_content_version(), std::memory_order_relaxed);
    } else {
        r.cpu_gen.fetch_add(1, std::memory_order_relaxed);
    }
    return d;
}

// Read the GPU contents of a texture/surface back into its level-0 CPU storage.
// Never call while holding registry_mutex or a resource mutex.
bool readback_into_storage(Resource& r) noexcept {
    ReadbackFn fn = g_readback_hook.load(std::memory_order_acquire);
    if (fn == nullptr || !r.storage || r.levels == 0 || r.lv.empty() || r.block_w > 1 ||
        r.block_h > 1) {
        return false;
    }
    const Level& L = r.lv[0];
    if (r.data_offset + L.offset + L.size > r.storage->size) {
        return false;
    }
    const uint32_t w = level_dim(r.width, 0);
    const uint32_t h = level_dim(r.height, 0);
    uint8_t* dst = r.storage->base + r.data_offset + L.offset;
    return fn(reinterpret_cast<uint64_t>(&r), dst, w, h, L.pitch, r.format);
}

// ---- private data keys ----------------------------------------------------

bool read_guid(uint64_t va, uint64_t& key) noexcept {
    if (va == 0) {
        return false;
    }
    const uint64_t lo = mem_read<uint64_t>(va);
    const uint64_t hi = mem_read<uint64_t>(va + 8);
    key = lo ^ (hi * 0x9E3779B97F4A7C15ULL);
    return true;
}

uint64_t fnv1a(const uint8_t* data, size_t size) noexcept {
    uint64_t h = 0xCBF29CE484222325ULL;
    for (size_t i = 0; i < size; ++i) {
        h ^= data[i];
        h *= 0x100000001B3ULL;
    }
    return h;
}

// ---- resource methods -----------------------------------------------------

void stub_s_ok(CPUContext* ctx) noexcept { ctx->rax = kS_OK; }

void res_query_interface(CPUContext* ctx) noexcept {
    bump(0);
    write_u64(ctx->r8, ctx->rcx);
    ctx->rax = kS_OK;
}

void res_add_ref(CPUContext* ctx) noexcept {
    bump(1);
    Resource* r = find(ctx->rcx);
    ctx->rax = (r != nullptr) ? r->ref.fetch_add(1, std::memory_order_acq_rel) + 1 : 1;
}

void res_release(CPUContext* ctx) noexcept {
    bump(2);
    Resource* r = find(ctx->rcx);
    if (r == nullptr) {
        ctx->rax = 0;
        return;
    }
    const uint32_t prev = r->ref.fetch_sub(1, std::memory_order_acq_rel);
    if (prev <= 1) {
        ctx->rax = 0;
        destroy_object(r);
        return;
    }
    ctx->rax = prev - 1;
}

void res_get_device(CPUContext* ctx) noexcept {
    bump(3);
    Resource* r = find(ctx->rcx);
    write_u64(ctx->rdx, (r != nullptr) ? r->device : 0);
    ctx->rax = kS_OK;
}

void res_set_private_data(CPUContext* ctx) noexcept {
    bump(4);
    Resource* r = find(ctx->rcx);
    uint64_t key = 0;
    const uint64_t data = ctx->r8;
    const uint64_t size = ctx->r9;
    if (r == nullptr || !read_guid(ctx->rdx, key)) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    if (size > kMaxPrivateData || (data == 0 && size != 0)) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    std::vector<uint8_t> blob(static_cast<size_t>(size));
    if (size != 0) {
        const uint8_t* src = mem_translate(data);
        if (src == nullptr) {
            ctx->rax = kD3DERR_INVALIDCALL;
            return;
        }
        std::memcpy(blob.data(), src, static_cast<size_t>(size));
    }
    std::lock_guard<std::mutex> lock(r->mtx);
    r->priv[key] = std::move(blob);
    ctx->rax = kS_OK;
}

void res_get_private_data(CPUContext* ctx) noexcept {
    bump(5);
    Resource* r = find(ctx->rcx);
    uint64_t key = 0;
    if (r == nullptr || ctx->r9 == 0 || !read_guid(ctx->rdx, key)) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    std::vector<uint8_t> blob;
    {
        std::lock_guard<std::mutex> lock(r->mtx);
        auto it = r->priv.find(key);
        if (it == r->priv.end()) {
            ctx->rax = kD3DERR_NOTFOUND;
            return;
        }
        blob = it->second;
    }
    const uint32_t have = static_cast<uint32_t>(blob.size());
    if (ctx->r8 == 0) {
        mem_write<uint32_t>(ctx->r9, have);
        ctx->rax = kS_OK;
        return;
    }
    uint32_t room = mem_read<uint32_t>(ctx->r9);
    const uint32_t copy = (room < have) ? room : have;
    if (copy != 0) {
        uint8_t* dst = mem_translate(ctx->r8);
        if (dst == nullptr) {
            ctx->rax = kD3DERR_INVALIDCALL;
            return;
        }
        std::memcpy(dst, blob.data(), copy);
    }
    mem_write<uint32_t>(ctx->r9, copy);
    ctx->rax = kS_OK;
}

void res_free_private_data(CPUContext* ctx) noexcept {
    bump(6);
    Resource* r = find(ctx->rcx);
    uint64_t key = 0;
    if (r == nullptr || !read_guid(ctx->rdx, key)) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    std::lock_guard<std::mutex> lock(r->mtx);
    r->priv.erase(key);
    ctx->rax = kS_OK;
}

void res_set_priority(CPUContext* ctx) noexcept {
    bump(7);
    Resource* r = find(ctx->rcx);
    if (r == nullptr) {
        ctx->rax = 0;
        return;
    }
    std::lock_guard<std::mutex> lock(r->mtx);
    const uint32_t prev = r->priority;
    r->priority = static_cast<uint32_t>(ctx->rdx);
    ctx->rax = prev;
}

void res_get_priority(CPUContext* ctx) noexcept {
    bump(8);
    Resource* r = find(ctx->rcx);
    ctx->rax = (r != nullptr) ? r->priority : 0;
}

void res_pre_load(CPUContext* ctx) noexcept {
    bump(9);
    ctx->rax = kS_OK;
}

void res_get_type(CPUContext* ctx) noexcept {
    bump(10);
    Resource* r = find(ctx->rcx);
    ctx->rax = (r != nullptr) ? static_cast<uint32_t>(r->kind) : 0;
}

void res_set_lod(CPUContext* ctx) noexcept {
    bump(11);
    Resource* r = find(ctx->rcx);
    if (r == nullptr) {
        ctx->rax = 0;
        return;
    }
    std::lock_guard<std::mutex> lock(r->mtx);
    const uint32_t prev = r->lod;
    r->lod = static_cast<uint32_t>(ctx->rdx);
    ctx->rax = prev;
}

void res_get_lod(CPUContext* ctx) noexcept {
    bump(12);
    Resource* r = find(ctx->rcx);
    ctx->rax = (r != nullptr) ? r->lod : 0;
}

void res_get_level_count(CPUContext* ctx) noexcept {
    bump(13);
    Resource* r = find(ctx->rcx);
    ctx->rax = (r != nullptr) ? r->levels : 0;
}

void res_set_autogen(CPUContext* ctx) noexcept {
    bump(14);
    Resource* r = find(ctx->rcx);
    if (r == nullptr) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    std::lock_guard<std::mutex> lock(r->mtx);
    r->autogen = static_cast<uint32_t>(ctx->rdx);
    ctx->rax = kS_OK;
}

void res_get_autogen(CPUContext* ctx) noexcept {
    bump(15);
    Resource* r = find(ctx->rcx);
    ctx->rax = (r != nullptr) ? r->autogen : 2;
}

void res_generate_mips(CPUContext* ctx) noexcept {
    bump(16);
    Resource* r = find(ctx->rcx);
    if (r != nullptr) {
        dirty_bump(*r);
    }
    ctx->rax = kS_OK;
}

// D3DSURFACE_DESC = { Format, Type, Usage, Pool, MultiSampleType, MultiSampleQuality,
//                     Width, Height } = 32 bytes.
// D3DVOLUME_DESC  = { Format, Type, Usage, Pool, Width, Height, Depth } = 28 bytes.
void write_surface_desc(const Resource& r, uint32_t type, uint32_t w, uint32_t h,
                        uint64_t va) noexcept {
    mem_write<uint32_t>(va + 0, r.format);
    mem_write<uint32_t>(va + 4, type);
    mem_write<uint32_t>(va + 8, r.usage);
    mem_write<uint32_t>(va + 12, r.pool);
    mem_write<uint32_t>(va + 16, 0);  // MultiSampleType
    mem_write<uint32_t>(va + 20, 0);  // MultiSampleQuality
    mem_write<uint32_t>(va + 24, w);
    mem_write<uint32_t>(va + 28, h);
}

void write_volume_desc(const Resource& r, uint32_t type, uint32_t w, uint32_t h, uint32_t d,
                       uint64_t va) noexcept {
    mem_write<uint32_t>(va + 0, r.format);
    mem_write<uint32_t>(va + 4, type);
    mem_write<uint32_t>(va + 8, r.usage);
    mem_write<uint32_t>(va + 12, r.pool);
    mem_write<uint32_t>(va + 16, w);
    mem_write<uint32_t>(va + 20, h);
    mem_write<uint32_t>(va + 24, d);
}

void write_buffer_desc(const Resource& r, uint64_t va) noexcept {
    mem_write<uint32_t>(va + 0, r.format);
    mem_write<uint32_t>(va + 4, (r.kind == Kind::VertexBuffer) ? 6U : 7U);
    mem_write<uint32_t>(va + 8, r.usage);
    mem_write<uint32_t>(va + 12, r.pool);
    mem_write<uint32_t>(va + 16, static_cast<uint32_t>(r.data_size));
    mem_write<uint32_t>(va + 20, r.fvf);
}

void res_get_level_desc(CPUContext* ctx) noexcept {
    bump(17);
    Resource* r = find(ctx->rcx);
    const uint32_t level = static_cast<uint32_t>(ctx->rdx);
    if (r == nullptr || ctx->r8 == 0 || level >= r->levels) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    const uint32_t w = level_dim(r->width, level);
    const uint32_t h = level_dim(r->height, level);
    if (r->kind == Kind::VolumeTexture) {
        write_volume_desc(*r, 4 /* D3DRTYPE_VOLUMETEXTURE */, w, h, level_dim(r->depth, level),
                          ctx->r8);
    } else {
        const uint32_t type = (r->kind == Kind::CubeTexture) ? 5U : 3U;
        write_surface_desc(*r, type, w, h, ctx->r8);
    }
    ctx->rax = kS_OK;
}

Resource* make_level_object(Resource* parent, uint32_t face, uint32_t level, bool volume) noexcept {
    if (parent == nullptr || face >= parent->faces || level >= parent->levels) {
        return nullptr;
    }
    auto* s = new_object(volume ? Kind::Volume : Kind::Surface,
                         volume ? kVtVolume : kVtSurface, parent->device);
    if (s == nullptr) {
        return nullptr;
    }
    const Level& L = parent->lv[static_cast<size_t>(face) * parent->levels + level];
    s->format = parent->format;
    s->usage = parent->usage;
    s->pool = parent->pool;
    s->block_bytes = parent->block_bytes;
    s->block_w = parent->block_w;
    s->block_h = parent->block_h;
    s->width = level_dim(parent->width, level);
    s->height = level_dim(parent->height, level);
    s->depth = volume ? level_dim(parent->depth, level) : 1;
    s->levels = 1;
    s->faces = 1;
    Level one = L;
    one.offset = 0;
    s->lv.push_back(one);
    s->data_size = L.size;
    s->storage = parent->storage;  // shares the texel memory; no copy
    s->data_offset = parent->data_offset + L.offset;
    s->container = parent;
    (void)parent->ref.fetch_add(1, std::memory_order_acq_rel);
    return s;
}

void res_tex_get_surface(CPUContext* ctx) noexcept {
    bump(18);
    Resource* r = find(ctx->rcx);
    const uint32_t level = static_cast<uint32_t>(ctx->rdx);
    Resource* s = make_level_object(r, 0, level, false);
    if (s == nullptr) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    write_u64(ctx->r8, reinterpret_cast<uint64_t>(s));
    ctx->rax = kS_OK;
}

void res_cube_get_surface(CPUContext* ctx) noexcept {
    bump(18);
    Resource* r = find(ctx->rcx);
    const uint32_t face = static_cast<uint32_t>(ctx->rdx);
    const uint32_t level = static_cast<uint32_t>(ctx->r8);
    Resource* s = make_level_object(r, face, level, false);
    if (s == nullptr) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    write_u64(ctx->r9, reinterpret_cast<uint64_t>(s));
    ctx->rax = kS_OK;
}

void res_volume_get_level(CPUContext* ctx) noexcept {
    bump(18);
    Resource* r = find(ctx->rcx);
    const uint32_t level = static_cast<uint32_t>(ctx->rdx);
    Resource* s = make_level_object(r, 0, level, true);
    if (s == nullptr) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    write_u64(ctx->r8, reinterpret_cast<uint64_t>(s));
    ctx->rax = kS_OK;
}

// Shared LockRect body for texture / cube / surface objects.
void lock_rect_common(CPUContext* ctx, uint32_t face, uint32_t level, uint64_t rect_out,
                      uint64_t rect_va, uint32_t flags) noexcept {
    Resource* r = find(ctx->rcx);
    if (r == nullptr || rect_out == 0 || level >= r->levels || face >= r->faces) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    const Level& L = r->lv[static_cast<size_t>(face) * r->levels + level];
    RectI rc{};
    if (!read_rect(rect_va, level_dim(r->width, level), level_dim(r->height, level), rc)) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    if (!r->storage || r->block_bytes == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    // Render-target/depth surfaces may hold GPU-only content. Read it back on a
    // lock-for-read (D3DLOCK_DISCARD = 0x2000 means the old content is not needed).
    if (face == 0 && level == 0 && (flags & 0x2000u) == 0 && (r->usage & 0x3) != 0) {
        readback_into_storage(*r);
    }
    const uint64_t off = r->data_offset + rect_offset(*r, L, rc);
    if (!in_bounds(*r, off, 1)) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    {
        std::lock_guard<std::mutex> lock(r->mtx);
        r->locked = true;
        r->locked_readonly = (flags & 0x10u) != 0;  // D3DLOCK_READONLY
    }
    // D3DLOCKED_RECT = { INT Pitch; (4 pad); void* pBits } = 16 bytes.
    mem_write<int32_t>(rect_out + 0, static_cast<int32_t>(L.pitch));
    mem_write<uint32_t>(rect_out + 4, 0);
    mem_write<uint64_t>(rect_out + 8,
                        reinterpret_cast<uint64_t>(r->storage->base + off));
    ctx->rax = kS_OK;
}

void res_tex_lock_rect(CPUContext* ctx) noexcept {
    bump(19);
    lock_rect_common(ctx, 0, static_cast<uint32_t>(ctx->rdx), ctx->r8, ctx->r9,
                     static_cast<uint32_t>(stack_arg(ctx, 0)));
}

void res_cube_lock_rect(CPUContext* ctx) noexcept {
    bump(19);
    lock_rect_common(ctx, static_cast<uint32_t>(ctx->rdx), static_cast<uint32_t>(ctx->r8),
                     ctx->r9, stack_arg(ctx, 0), static_cast<uint32_t>(stack_arg(ctx, 1)));
}

void res_surface_lock_rect(CPUContext* ctx) noexcept {
    bump(13);
    lock_rect_common(ctx, 0, 0, ctx->rdx, ctx->r8, static_cast<uint32_t>(ctx->r9));
}

void unlock_common(CPUContext* ctx, uint32_t level) noexcept {
    Resource* r = find(ctx->rcx);
    if (r == nullptr || level >= r->levels) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    bool readonly = false;
    {
        std::lock_guard<std::mutex> lock(r->mtx);
        readonly = r->locked_readonly;
        r->locked = false;
        r->locked_readonly = false;
    }
    if (!readonly) dirty_bump(*r);
    ctx->rax = kS_OK;
}

void res_unlock_rect(CPUContext* ctx) noexcept {
    bump(20);
    unlock_common(ctx, static_cast<uint32_t>(ctx->rdx));
}

// IDirect3DSurface9::UnlockRect() takes no arguments.
void res_surface_unlock_rect(CPUContext* ctx) noexcept {
    bump(14);
    unlock_common(ctx, 0);
}

// IDirect3DCubeTexture9::UnlockRect(FaceType, Level): level is the 2nd argument.
void res_cube_unlock_rect(CPUContext* ctx) noexcept {
    bump(20);
    unlock_common(ctx, static_cast<uint32_t>(ctx->r8));
}

// Box lock: D3DBOX = { Left, Top, Right, Bottom, Front, Back } (24 bytes).
// D3DLOCKED_BOX = { INT RowPitch; INT SlicePitch; void* pBits } = 16 bytes.
void lock_box_common(CPUContext* ctx, uint32_t level, uint64_t box_out, uint64_t box_va) noexcept {
    Resource* r = find(ctx->rcx);
    if (r == nullptr || box_out == 0 || level >= r->levels) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    const uint32_t w = level_dim(r->width, level);
    const uint32_t h = level_dim(r->height, level);
    const uint32_t d = level_dim(r->depth, level);
    uint32_t left = 0;
    uint32_t top = 0;
    uint32_t front = 0;
    uint32_t right = w;
    uint32_t bottom = h;
    uint32_t back = d;
    if (box_va != 0) {
        left = mem_read<uint32_t>(box_va + 0);
        top = mem_read<uint32_t>(box_va + 4);
        right = mem_read<uint32_t>(box_va + 8);
        bottom = mem_read<uint32_t>(box_va + 12);
        front = mem_read<uint32_t>(box_va + 16);
        back = mem_read<uint32_t>(box_va + 20);
        if (right <= left || bottom <= top || back <= front || right > w || bottom > h ||
            back > d) {
            ctx->rax = kD3DERR_INVALIDCALL;
            return;
        }
    }
    if (!r->storage || r->block_bytes == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    const Level& L = r->lv[level];
    const uint64_t slice = static_cast<uint64_t>(L.pitch) * L.rows;
    const uint64_t off = r->data_offset + rect_offset(*r, L, {static_cast<int32_t>(left),
                                                              static_cast<int32_t>(top),
                                                              static_cast<int32_t>(right),
                                                              static_cast<int32_t>(bottom)}) +
                         static_cast<uint64_t>(front) * slice;
    if (!in_bounds(*r, off, 1)) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    {
        std::lock_guard<std::mutex> lock(r->mtx);
        r->locked = true;
    }
    mem_write<int32_t>(box_out + 0, static_cast<int32_t>(L.pitch));
    mem_write<int32_t>(box_out + 4, static_cast<int32_t>(slice));
    mem_write<uint64_t>(box_out + 8, reinterpret_cast<uint64_t>(r->storage->base + off));
    ctx->rax = kS_OK;
}

void res_lock_box(CPUContext* ctx) noexcept {
    bump(19);
    lock_box_common(ctx, static_cast<uint32_t>(ctx->rdx), ctx->r8, ctx->r9);
}

void res_volume_lock_box(CPUContext* ctx) noexcept {
    bump(9);
    lock_box_common(ctx, 0, ctx->rdx, ctx->r8);
}

void res_unlock_box(CPUContext* ctx) noexcept {
    bump(20);
    unlock_common(ctx, static_cast<uint32_t>(ctx->rdx));
}

void res_volume_unlock_box(CPUContext* ctx) noexcept {
    bump(10);
    unlock_common(ctx, 0);
}

void res_add_dirty_rect(CPUContext* ctx) noexcept {
    bump(21);
    Resource* r = find(ctx->rcx);
    if (r == nullptr) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    if (ctx->rdx != 0) {
        dirty_bump(*r);
    }
    ctx->rax = kS_OK;
}

void res_add_dirty_box(CPUContext* ctx) noexcept {
    bump(21);
    Resource* r = find(ctx->rcx);
    if (r == nullptr) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    if (ctx->rdx != 0) {
        dirty_bump(*r);
    }
    ctx->rax = kS_OK;
}

void res_buffer_lock(CPUContext* ctx) noexcept {
    bump(11);
    Resource* r = find(ctx->rcx);
    if (r == nullptr || ctx->r9 == 0 || !r->storage) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    const uint64_t offset = static_cast<uint32_t>(ctx->rdx);
    uint64_t size = static_cast<uint32_t>(ctx->r8);
    if (offset >= r->data_size) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    if (size == 0) {
        size = r->data_size - offset;
    }
    if (size == 0 || size > r->data_size - offset) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    {
        std::lock_guard<std::mutex> lock(r->mtx);
        r->locked = true;
    }
    write_u64(ctx->r9, reinterpret_cast<uint64_t>(r->storage->base + r->data_offset + offset));
    ctx->rax = kS_OK;
}

void res_buffer_unlock(CPUContext* ctx) noexcept {
    bump(12);
    Resource* r = find(ctx->rcx);
    if (r == nullptr) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    {
        std::lock_guard<std::mutex> lock(r->mtx);
        r->locked = false;
    }
    dirty_bump(*r);
    ctx->rax = kS_OK;
}

void res_buffer_get_desc(CPUContext* ctx) noexcept {
    bump(13);
    Resource* r = find(ctx->rcx);
    if (r == nullptr || ctx->rdx == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    write_buffer_desc(*r, ctx->rdx);
    ctx->rax = kS_OK;
}

void res_surface_get_container(CPUContext* ctx) noexcept {
    bump(11);
    Resource* r = find(ctx->rcx);
    if (r == nullptr || ctx->r8 == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    if (r->container != nullptr) {
        (void)r->container->ref.fetch_add(1, std::memory_order_acq_rel);
        write_u64(ctx->r8, reinterpret_cast<uint64_t>(r->container));
    } else {
        write_u64(ctx->r8, r->device);
    }
    ctx->rax = kS_OK;
}

void res_surface_get_desc(CPUContext* ctx) noexcept {
    bump(12);
    Resource* r = find(ctx->rcx);
    if (r == nullptr || ctx->rdx == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    if (r->kind == Kind::Volume) {
        write_volume_desc(*r, 2 /* D3DRTYPE_VOLUME */, r->width, r->height, r->depth, ctx->rdx);
    } else {
        write_surface_desc(*r, 1 /* D3DRTYPE_SURFACE */, r->width, r->height, ctx->rdx);
    }
    ctx->rax = kS_OK;
}

void res_get_dc(CPUContext* ctx) noexcept {
    bump(15);
    write_u64(ctx->rdx, 0);
    ctx->rax = kS_OK;
}

void res_release_dc(CPUContext* ctx) noexcept {
    bump(16);
    ctx->rax = kS_OK;
}

void res_shader_get_function(CPUContext* ctx) noexcept {
    bump(4);
    Resource* r = find(ctx->rcx);
    if (r == nullptr || ctx->r8 == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    const uint32_t have = static_cast<uint32_t>(r->code.size());
    if (ctx->rdx == 0) {
        mem_write<uint32_t>(ctx->r8, have);
        ctx->rax = kS_OK;
        return;
    }
    const uint32_t room = mem_read<uint32_t>(ctx->r8);
    if (room < have) {
        ctx->rax = kD3DERR_MOREDATA;
        return;
    }
    uint8_t* dst = mem_translate(ctx->rdx);
    if (dst == nullptr) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    std::memcpy(dst, r->code.data(), have);
    mem_write<uint32_t>(ctx->r8, have);
    ctx->rax = kS_OK;
}

void res_decl_get_declaration(CPUContext* ctx) noexcept {
    bump(4);
    Resource* r = find(ctx->rcx);
    if (r == nullptr || ctx->r8 == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    const uint32_t count = static_cast<uint32_t>(r->code.size() / 8);
    if (ctx->rdx == 0) {
        mem_write<uint32_t>(ctx->r8, count);
        ctx->rax = kS_OK;
        return;
    }
    const uint32_t room = mem_read<uint32_t>(ctx->r8);
    if (room < count) {
        ctx->rax = kD3DERR_MOREDATA;
        return;
    }
    uint8_t* dst = mem_translate(ctx->rdx);
    if (dst == nullptr) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    std::memcpy(dst, r->code.data(), r->code.size());
    mem_write<uint32_t>(ctx->r8, count);
    ctx->rax = kS_OK;
}

// ---- vtables --------------------------------------------------------------

const Vtable* vtable_for(VtKind kind) noexcept {
    static const Vtable kCommon = []() {
        Vtable v{};
        for (auto& m : v.m) m = res_method<&stub_s_ok>();
        v.m[0] = res_method<&res_query_interface>();
        v.m[1] = res_method<&res_add_ref>();
        v.m[2] = res_method<&res_release>();
        v.m[3] = res_method<&res_get_device>();
        v.m[4] = res_method<&res_set_private_data>();
        v.m[5] = res_method<&res_get_private_data>();
        v.m[6] = res_method<&res_free_private_data>();
        v.m[7] = res_method<&res_set_priority>();
        v.m[8] = res_method<&res_get_priority>();
        v.m[9] = res_method<&res_pre_load>();
        v.m[10] = res_method<&res_get_type>();
        return v;
    }();
    static const Vtable kTex = []() {
        Vtable v = kCommon;
        v.m[11] = res_method<&res_set_lod>();
        v.m[12] = res_method<&res_get_lod>();
        v.m[13] = res_method<&res_get_level_count>();
        v.m[14] = res_method<&res_set_autogen>();
        v.m[15] = res_method<&res_get_autogen>();
        v.m[16] = res_method<&res_generate_mips>();
        v.m[17] = res_method<&res_get_level_desc>();
        v.m[18] = res_method<&res_tex_get_surface>();
        v.m[19] = res_method<&res_tex_lock_rect>();
        v.m[20] = res_method<&res_unlock_rect>();
        v.m[21] = res_method<&res_add_dirty_rect>();
        return v;
    }();
    static const Vtable kCube = []() {
        Vtable v = kCommon;
        v.m[11] = res_method<&res_set_lod>();
        v.m[12] = res_method<&res_get_lod>();
        v.m[13] = res_method<&res_get_level_count>();
        v.m[14] = res_method<&res_set_autogen>();
        v.m[15] = res_method<&res_get_autogen>();
        v.m[16] = res_method<&res_generate_mips>();
        v.m[17] = res_method<&res_get_level_desc>();
        v.m[18] = res_method<&res_cube_get_surface>();
        v.m[19] = res_method<&res_cube_lock_rect>();
        v.m[20] = res_method<&res_cube_unlock_rect>();
        v.m[21] = res_method<&res_add_dirty_rect>();
        return v;
    }();
    static const Vtable kVolumeTexture = []() {
        Vtable v = kCommon;
        v.m[11] = res_method<&res_set_lod>();
        v.m[12] = res_method<&res_get_lod>();
        v.m[13] = res_method<&res_get_level_count>();
        v.m[14] = res_method<&res_set_autogen>();
        v.m[15] = res_method<&res_get_autogen>();
        v.m[16] = res_method<&res_generate_mips>();
        v.m[17] = res_method<&res_get_level_desc>();
        v.m[18] = res_method<&res_volume_get_level>();
        v.m[19] = res_method<&res_lock_box>();
        v.m[20] = res_method<&res_unlock_box>();
        v.m[21] = res_method<&res_add_dirty_box>();
        return v;
    }();
    static const Vtable kBuffer = []() {
        Vtable v = kCommon;
        v.m[11] = res_method<&res_buffer_lock>();
        v.m[12] = res_method<&res_buffer_unlock>();
        v.m[13] = res_method<&res_buffer_get_desc>();
        return v;
    }();
    static const Vtable kSurfaceVt = []() {
        Vtable v = kCommon;
        v.m[11] = res_method<&res_surface_get_container>();
        v.m[12] = res_method<&res_surface_get_desc>();
        v.m[13] = res_method<&res_surface_lock_rect>();
        v.m[14] = res_method<&res_surface_unlock_rect>();
        v.m[15] = res_method<&res_get_dc>();
        v.m[16] = res_method<&res_release_dc>();
        return v;
    }();
    static const Vtable kVolumeVt = []() {
        Vtable v{};
        for (auto& m : v.m) m = res_method<&stub_s_ok>();
        v.m[0] = res_method<&res_query_interface>();
        v.m[1] = res_method<&res_add_ref>();
        v.m[2] = res_method<&res_release>();
        v.m[3] = res_method<&res_get_device>();
        v.m[4] = res_method<&res_set_private_data>();
        v.m[5] = res_method<&res_get_private_data>();
        v.m[6] = res_method<&res_free_private_data>();
        v.m[7] = res_method<&res_surface_get_container>();
        v.m[8] = res_method<&res_surface_get_desc>();
        v.m[9] = res_method<&res_volume_lock_box>();
        v.m[10] = res_method<&res_volume_unlock_box>();
        return v;
    }();
    static const Vtable kShader = []() {
        Vtable v{};
        for (auto& m : v.m) m = res_method<&stub_s_ok>();
        v.m[0] = res_method<&res_query_interface>();
        v.m[1] = res_method<&res_add_ref>();
        v.m[2] = res_method<&res_release>();
        v.m[3] = res_method<&res_get_device>();
        v.m[4] = res_method<&res_shader_get_function>();
        return v;
    }();
    static const Vtable kDecl = []() {
        Vtable v{};
        for (auto& m : v.m) m = res_method<&stub_s_ok>();
        v.m[0] = res_method<&res_query_interface>();
        v.m[1] = res_method<&res_add_ref>();
        v.m[2] = res_method<&res_release>();
        v.m[3] = res_method<&res_get_device>();
        v.m[4] = res_method<&res_decl_get_declaration>();
        return v;
    }();

    switch (kind) {
        case kVtTexture: return &kTex;
        case kVtCube: return &kCube;
        case kVtVolumeTexture: return &kVolumeTexture;
        case kVtBuffer: return &kBuffer;
        case kVtSurface: return &kSurfaceVt;
        case kVtVolume: return &kVolumeVt;
        case kVtShader: return &kShader;
        case kVtDeclaration: return &kDecl;
        default: return &kSurfaceVt;
    }
}

// ---- object creation ------------------------------------------------------

Resource* create_texture_object(Kind kind, VtKind vt, uint64_t device, uint32_t w, uint32_t h,
                                uint32_t d, uint32_t levels, uint32_t usage, uint32_t format,
                                uint32_t pool, uint32_t faces) noexcept {
    auto* r = new_object(kind, vt, device);
    if (r == nullptr) {
        return nullptr;
    }
    if (!setup_geometry(*r, w, h, d, levels, usage, format, pool, faces)) {
        destroy_object(r);
        return nullptr;
    }
    if (!alloc_data(*r)) {
        destroy_object(r);
        return nullptr;
    }
    return r;
}

Resource* create_buffer_object(Kind kind, uint64_t device, uint32_t length, uint32_t usage,
                               uint32_t format_or_fvf, uint32_t pool) noexcept {
    auto* r = new_object(kind, kVtBuffer, device);
    if (r == nullptr) {
        return nullptr;
    }
    r->usage = usage;
    r->pool = pool;
    r->format = format_or_fvf;
    if (kind == Kind::VertexBuffer) {
        r->fvf = format_or_fvf;
    }
    r->width = length;
    r->height = 1;
    r->depth = 1;
    r->levels = 1;
    r->faces = 1;
    r->block_bytes = 1;
    Level L{};
    L.pitch = length;
    L.rows = 1;
    L.depth = 1;
    L.offset = 0;
    L.size = length;
    r->lv.push_back(L);
    r->data_size = length;
    if (length > kMaxBytes || !alloc_data(*r)) {
        destroy_object(r);
        return nullptr;
    }
    return r;
}

Resource* create_surface_object(uint64_t device, uint32_t w, uint32_t h, uint32_t format,
                                uint32_t usage, uint32_t pool) noexcept {
    return create_texture_object(Kind::Surface, kVtSurface, device, w, h, 1, 1, usage, format,
                                 pool, 1);
}

}  // namespace

// ---- device create methods (declared in d3d9_resources.h) -----------------

void create_texture(CPUContext* ctx) noexcept {
    bump(23);
    const uint32_t w = static_cast<uint32_t>(ctx->rdx);
    const uint32_t h = static_cast<uint32_t>(ctx->r8);
    const uint32_t levels = static_cast<uint32_t>(ctx->r9);
    const uint32_t usage = static_cast<uint32_t>(stack_arg(ctx, 0));
    const uint32_t format = static_cast<uint32_t>(stack_arg(ctx, 1));
    const uint32_t pool = static_cast<uint32_t>(stack_arg(ctx, 2));
    const uint64_t out = stack_arg(ctx, 3);
    if (out == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    Resource* r = create_texture_object(Kind::Texture, kVtTexture, ctx->rcx, w, h, 1, levels,
                                        usage, format, pool, 1);
    if (r == nullptr) {
        write_u64(out, 0);
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    write_u64(out, reinterpret_cast<uint64_t>(r));
    ctx->rax = kS_OK;
}

void create_volume_texture(CPUContext* ctx) noexcept {
    bump(24);
    const uint32_t w = static_cast<uint32_t>(ctx->rdx);
    const uint32_t h = static_cast<uint32_t>(ctx->r8);
    const uint32_t d = static_cast<uint32_t>(ctx->r9);
    const uint32_t levels = static_cast<uint32_t>(stack_arg(ctx, 0));
    const uint32_t usage = static_cast<uint32_t>(stack_arg(ctx, 1));
    const uint32_t format = static_cast<uint32_t>(stack_arg(ctx, 2));
    const uint32_t pool = static_cast<uint32_t>(stack_arg(ctx, 3));
    const uint64_t out = stack_arg(ctx, 4);
    if (out == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    Resource* r = create_texture_object(Kind::VolumeTexture, kVtVolumeTexture, ctx->rcx, w, h, d,
                                        levels, usage, format, pool, 1);
    if (r == nullptr) {
        write_u64(out, 0);
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    write_u64(out, reinterpret_cast<uint64_t>(r));
    ctx->rax = kS_OK;
}

void create_cube_texture(CPUContext* ctx) noexcept {
    bump(25);
    const uint32_t edge = static_cast<uint32_t>(ctx->rdx);
    const uint32_t levels = static_cast<uint32_t>(ctx->r8);
    const uint32_t usage = static_cast<uint32_t>(ctx->r9);
    const uint32_t format = static_cast<uint32_t>(stack_arg(ctx, 0));
    const uint32_t pool = static_cast<uint32_t>(stack_arg(ctx, 1));
    const uint64_t out = stack_arg(ctx, 2);
    if (out == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    Resource* r = create_texture_object(Kind::CubeTexture, kVtCube, ctx->rcx, edge, edge, 1, levels,
                                        usage, format, pool, kMaxFaces);
    if (r == nullptr) {
        write_u64(out, 0);
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    write_u64(out, reinterpret_cast<uint64_t>(r));
    ctx->rax = kS_OK;
}

void create_vertex_buffer(CPUContext* ctx) noexcept {
    bump(26);
    const uint32_t length = static_cast<uint32_t>(ctx->rdx);
    const uint32_t usage = static_cast<uint32_t>(ctx->r8);
    const uint32_t fvf = static_cast<uint32_t>(ctx->r9);
    const uint32_t pool = static_cast<uint32_t>(stack_arg(ctx, 0));
    const uint64_t out = stack_arg(ctx, 1);
    if (out == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    Resource* r = create_buffer_object(Kind::VertexBuffer, ctx->rcx, length, usage, fvf, pool);
    if (r == nullptr) {
        write_u64(out, 0);
        ctx->rax = (length == 0 || length > kMaxBytes) ? kD3DERR_INVALIDCALL
                                                       : kD3DERR_OUTOFVIDEOMEMORY;
        return;
    }
    write_u64(out, reinterpret_cast<uint64_t>(r));
    ctx->rax = kS_OK;
}

void create_index_buffer(CPUContext* ctx) noexcept {
    bump(27);
    const uint32_t length = static_cast<uint32_t>(ctx->rdx);
    const uint32_t usage = static_cast<uint32_t>(ctx->r8);
    const uint32_t format = static_cast<uint32_t>(ctx->r9);
    const uint32_t pool = static_cast<uint32_t>(stack_arg(ctx, 0));
    const uint64_t out = stack_arg(ctx, 1);
    if (out == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    Resource* r = create_buffer_object(Kind::IndexBuffer, ctx->rcx, length, usage, format, pool);
    if (r == nullptr) {
        write_u64(out, 0);
        ctx->rax = (length == 0 || length > kMaxBytes) ? kD3DERR_INVALIDCALL
                                                       : kD3DERR_OUTOFVIDEOMEMORY;
        return;
    }
    write_u64(out, reinterpret_cast<uint64_t>(r));
    ctx->rax = kS_OK;
}

void create_render_target(CPUContext* ctx) noexcept {
    bump(28);
    const uint32_t w = static_cast<uint32_t>(ctx->rdx);
    const uint32_t h = static_cast<uint32_t>(ctx->r8);
    const uint32_t format = static_cast<uint32_t>(ctx->r9);
    const uint64_t out = stack_arg(ctx, 3);  // arg7: MultiSample, Quality, Lockable, ppSurface
    if (out == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    Resource* r = create_surface_object(ctx->rcx, w, h, format, 1, 0);  // D3DUSAGE_RENDERTARGET
    if (r == nullptr) {
        write_u64(out, 0);
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    write_u64(out, reinterpret_cast<uint64_t>(r));
    ctx->rax = kS_OK;
}

void create_depth_stencil_surface(CPUContext* ctx) noexcept {
    bump(29);
    const uint32_t w = static_cast<uint32_t>(ctx->rdx);
    const uint32_t h = static_cast<uint32_t>(ctx->r8);
    const uint32_t format = static_cast<uint32_t>(ctx->r9);
    const uint64_t out = stack_arg(ctx, 3);
    if (out == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    Resource* r = create_surface_object(ctx->rcx, w, h, format, 2, 0);  // D3DUSAGE_DEPTHSTENCIL
    if (r == nullptr) {
        write_u64(out, 0);
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    write_u64(out, reinterpret_cast<uint64_t>(r));
    ctx->rax = kS_OK;
}

void create_offscreen_plain_surface(CPUContext* ctx) noexcept {
    bump(36);
    const uint32_t w = static_cast<uint32_t>(ctx->rdx);
    const uint32_t h = static_cast<uint32_t>(ctx->r8);
    const uint32_t format = static_cast<uint32_t>(ctx->r9);
    const uint32_t pool = static_cast<uint32_t>(stack_arg(ctx, 0));
    const uint64_t out = stack_arg(ctx, 1);
    if (out == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    Resource* r = create_surface_object(ctx->rcx, w, h, format, 0, pool);
    if (r == nullptr) {
        write_u64(out, 0);
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    write_u64(out, reinterpret_cast<uint64_t>(r));
    ctx->rax = kS_OK;
}

void create_vertex_declaration(CPUContext* ctx) noexcept {
    bump(86);
    const uint64_t elements_va = ctx->rdx;
    const uint64_t out = ctx->r8;
    if (elements_va == 0 || out == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    auto* r = new_object(Kind::VertexDeclaration, kVtDeclaration, ctx->rcx);
    if (r == nullptr) {
        write_u64(out, 0);
        ctx->rax = kD3DERR_OUTOFVIDEOMEMORY;
        return;
    }
    // Each D3DVERTEXELEMENT9 is 8 bytes; the list ends with Stream == 0xFF.
    for (uint32_t i = 0; i < kMaxElements; ++i) {
        for (uint32_t b = 0; b < 8; ++b) {
            r->code.push_back(mem_read<uint8_t>(elements_va + static_cast<uint64_t>(i) * 8 + b));
        }
        if (mem_read<uint8_t>(elements_va + static_cast<uint64_t>(i) * 8) == 0xFF) {
            break;
        }
    }
    r->hash = fnv1a(r->code.data(), r->code.size());
    write_u64(out, reinterpret_cast<uint64_t>(r));
    ctx->rax = kS_OK;
}

void create_shader_common(CPUContext* ctx, Kind kind, uint32_t slot) noexcept {
    bump(slot);
    const uint64_t code_va = ctx->rdx;
    const uint64_t out = ctx->r8;
    if (code_va == 0 || out == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    auto* r = new_object(kind, kVtShader, ctx->rcx);
    if (r == nullptr) {
        write_u64(out, 0);
        ctx->rax = kD3DERR_OUTOFVIDEOMEMORY;
        return;
    }
    // The first DWORD is the version token, the last is 0x0000FFFF.
    const uint32_t first = mem_read<uint32_t>(code_va);
    r->code_version = first;
    bool ended = false;
    for (uint32_t i = 0; i < kMaxShaderBytes / 4; ++i) {
        const uint32_t dword = mem_read<uint32_t>(code_va + static_cast<uint64_t>(i) * 4);
        for (uint32_t b = 0; b < 4; ++b) {
            r->code.push_back(static_cast<uint8_t>((dword >> (8 * b)) & 0xFFu));
        }
        if (dword == 0x0000FFFFu) {
            ended = true;
            break;
        }
    }
    if (!ended) {
        destroy_object(r);
        write_u64(out, 0);
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    r->hash = fnv1a(r->code.data(), r->code.size());
    write_u64(out, reinterpret_cast<uint64_t>(r));
    ctx->rax = kS_OK;
}

void create_vertex_shader(CPUContext* ctx) noexcept { create_shader_common(ctx, Kind::VertexShader, 91); }
void create_pixel_shader(CPUContext* ctx) noexcept { create_shader_common(ctx, Kind::PixelShader, 106); }

// ---- device copies --------------------------------------------------------

// Row bytes for a rect of `width` pixels in format `r`.
uint32_t row_bytes_for(const Resource& r, uint32_t width) noexcept {
    if (r.block_w > 1 || r.block_h > 1) {
        return ((width + r.block_w - 1) / r.block_w) * r.block_bytes;
    }
    return width * r.block_bytes;
}

uint32_t rows_for(const Resource& r, uint32_t height) noexcept {
    if (r.block_w > 1 || r.block_h > 1) {
        return (height + r.block_h - 1) / r.block_h;
    }
    return height;
}

void update_surface(CPUContext* ctx) noexcept {
    bump(30);
    Resource* s = find(ctx->rdx);
    Resource* d = find(ctx->r9);
    if (s == nullptr || d == nullptr || s->levels == 0 || d->levels == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    const uint32_t sw = level_dim(s->width, 0);
    const uint32_t sh = level_dim(s->height, 0);
    const uint32_t dw = level_dim(d->width, 0);
    const uint32_t dh = level_dim(d->height, 0);
    RectI sr{};
    if (!read_rect(ctx->r8, sw, sh, sr)) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    int32_t dx = 0;
    int32_t dy = 0;
    if (stack_arg(ctx, 0) != 0) {
        dx = mem_read<int32_t>(stack_arg(ctx, 0) + 0);
        dy = mem_read<int32_t>(stack_arg(ctx, 0) + 4);
    }
    if (dx < 0 || dy < 0 || static_cast<uint32_t>(dx) >= dw || static_cast<uint32_t>(dy) >= dh) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    uint32_t w = static_cast<uint32_t>(sr.right - sr.left);
    uint32_t h = static_cast<uint32_t>(sr.bottom - sr.top);
    if (static_cast<uint32_t>(dx) + w > dw) {
        w = dw - static_cast<uint32_t>(dx);
    }
    if (static_cast<uint32_t>(dy) + h > dh) {
        h = dh - static_cast<uint32_t>(dy);
    }
    if (w == 0 || h == 0 || s->block_bytes != d->block_bytes || s->block_w != d->block_w) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    readback_into_storage(*s);  // source surface may hold GPU-only content
    const Level& sl = s->lv[0];
    const Level& dl = d->lv[0];
    const uint64_t soff = s->data_offset +
                          rect_offset(*s, sl, sr);
    const uint64_t doff = d->data_offset + rect_offset(*d, dl, {dx, dy, dx + static_cast<int32_t>(w),
                                                                dy + static_cast<int32_t>(h)});
    const uint32_t srw = row_bytes_for(*s, w);
    const uint32_t rows = rows_for(*s, h);
    if (!copy_rows(*s, soff, sl.pitch, *d, doff, dl.pitch, rows, srw)) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    dirty_bump(*d);
    ctx->rax = kS_OK;
}

void update_texture(CPUContext* ctx) noexcept {
    bump(31);
    Resource* s = find(ctx->rdx);
    Resource* d = find(ctx->r8);
    if (s == nullptr || d == nullptr) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    const uint32_t faces = (s->faces < d->faces) ? s->faces : d->faces;
    const uint32_t levels = (s->levels < d->levels) ? s->levels : d->levels;
    readback_into_storage(*s);  // source texture may hold GPU-only content
    for (uint32_t face = 0; face < faces; ++face) {
        for (uint32_t level = 0; level < levels; ++level) {
            const Level& sl = s->lv[static_cast<size_t>(face) * s->levels + level];
            const Level& dl = d->lv[static_cast<size_t>(face) * d->levels + level];
            const uint32_t rows = (sl.rows < dl.rows) ? sl.rows : dl.rows;
            const uint32_t bytes = (sl.pitch < dl.pitch) ? sl.pitch : dl.pitch;
            if (!copy_rows(*s, s->data_offset + sl.offset, sl.pitch, *d, d->data_offset + dl.offset,
                           dl.pitch, rows, bytes)) {
                ctx->rax = kD3DERR_INVALIDCALL;
                return;
            }
        }
    }
    dirty_bump(*d);
    ctx->rax = kS_OK;
}

void get_render_target_data(CPUContext* ctx) noexcept {
    bump(32);
    Resource* s = find(ctx->rdx);
    Resource* d = find(ctx->r8);
    if (s == nullptr || d == nullptr) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    // First try a direct GPU -> CPU-storage readback into the destination format.
    ReadbackFn fn = g_readback_hook.load(std::memory_order_acquire);
    if (fn != nullptr && d->storage && !d->lv.empty() && d->block_w == 1 && d->block_h == 1) {
        const Level& dl = d->lv[0];
        const uint32_t dw = level_dim(d->width, 0);
        const uint32_t dh = level_dim(d->height, 0);
        uint8_t* dst = d->storage->base + d->data_offset + dl.offset;
        if (dl.size >= static_cast<uint64_t>(dw) * dh * d->block_bytes &&
            fn(reinterpret_cast<uint64_t>(s), dst, dw, dh, dl.pitch, d->format)) {
            dirty_bump(*d);
            ctx->rax = kS_OK;
            return;
        }
    }
    readback_into_storage(*s);  // fall back: sync source storage, then copy
    const Level& sl = s->lv[0];
    const Level& dl = d->lv[0];
    const uint32_t rows = (sl.rows < dl.rows) ? sl.rows : dl.rows;
    const uint32_t bytes = (sl.pitch < dl.pitch) ? sl.pitch : dl.pitch;
    if (!copy_rows(*s, s->data_offset + sl.offset, sl.pitch, *d, d->data_offset + dl.offset,
                   dl.pitch, rows, bytes)) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    dirty_bump(*d);
    ctx->rax = kS_OK;
}

bool copy_nearest(const Resource& s, const RectI& sr, const Resource& d, const RectI& dr) noexcept {
    if (s.block_w > 1 || s.block_h > 1 || s.block_bytes != d.block_bytes) {
        return false;
    }
    const uint32_t bpp = s.block_bytes;
    if (bpp == 0 || bpp > 4 || d.block_bytes != bpp) {
        return false;
    }
    const Level& sl = s.lv[0];
    const Level& dl = d.lv[0];
    const uint32_t sw = static_cast<uint32_t>(sr.right - sr.left);
    const uint32_t sh = static_cast<uint32_t>(sr.bottom - sr.top);
    const uint32_t dw = static_cast<uint32_t>(dr.right - dr.left);
    const uint32_t dh = static_cast<uint32_t>(dr.bottom - dr.top);
    if (sw == 0 || sh == 0 || dw == 0 || dh == 0) {
        return true;
    }
    const uint64_t soff = s.data_offset + sl.offset +
                          static_cast<uint64_t>(sr.top) * sl.pitch +
                          static_cast<uint64_t>(sr.left) * bpp;
    const uint64_t doff = d.data_offset + dl.offset +
                          static_cast<uint64_t>(dr.top) * dl.pitch +
                          static_cast<uint64_t>(dr.left) * bpp;
    const uint64_t slen = static_cast<uint64_t>(sh - 1) * sl.pitch + static_cast<uint64_t>(sw) * bpp;
    const uint64_t dlen = static_cast<uint64_t>(dh - 1) * dl.pitch + static_cast<uint64_t>(dw) * bpp;
    if (!in_bounds(s, soff, slen) || !in_bounds(d, doff, dlen)) {
        return false;
    }
    const uint8_t* sb = s.storage->base + soff;
    uint8_t* db = d.storage->base + doff;
    uint8_t pixel[4] = {0, 0, 0, 0};
    for (uint32_t y = 0; y < dh; ++y) {
        const uint32_t sy = static_cast<uint32_t>(static_cast<uint64_t>(y) * sh / dh);
        const uint8_t* srow = sb + static_cast<uint64_t>(sy) * sl.pitch;
        uint8_t* drow = db + static_cast<uint64_t>(y) * dl.pitch;
        for (uint32_t x = 0; x < dw; ++x) {
            const uint32_t sx = static_cast<uint32_t>(static_cast<uint64_t>(x) * sw / dw);
            std::memcpy(pixel, srow + static_cast<uint64_t>(sx) * bpp, bpp);
            std::memcpy(drow + static_cast<uint64_t>(x) * bpp, pixel, bpp);
        }
    }
    return true;
}

int g_stretch_logged = 0;

void stretch_rect(CPUContext* ctx) noexcept {
    bump(34);
    Resource* s = find(ctx->rdx);
    Resource* d = find(ctx->r9);
    if (s == nullptr || d == nullptr) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    const uint32_t sw = level_dim(s->width, 0);
    const uint32_t sh = level_dim(s->height, 0);
    const uint32_t dw = level_dim(d->width, 0);
    const uint32_t dh = level_dim(d->height, 0);
    RectI sr{};
    RectI dr{};
    if (!read_rect(ctx->r8, sw, sh, sr) || !read_rect(stack_arg(ctx, 0), dw, dh, dr)) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    readback_into_storage(*s);  // source may hold GPU-rendered content
    const uint32_t srw = static_cast<uint32_t>(sr.right - sr.left);
    const uint32_t srh = static_cast<uint32_t>(sr.bottom - sr.top);
    const uint32_t drw = static_cast<uint32_t>(dr.right - dr.left);
    const uint32_t drh = static_cast<uint32_t>(dr.bottom - dr.top);
    const Level& sl = s->lv[0];
    const Level& dl = d->lv[0];
    if (s->format == d->format && srw == drw && srh == drh) {
        const uint64_t soff = s->data_offset + rect_offset(*s, sl, sr);
        const uint64_t doff = d->data_offset + rect_offset(*d, dl, dr);
        if (!copy_rows(*s, soff, sl.pitch, *d, doff, dl.pitch, rows_for(*s, srh),
                       row_bytes_for(*s, srw))) {
            ctx->rax = kD3DERR_INVALIDCALL;
            return;
        }
        dirty_bump(*d);
        ctx->rax = kS_OK;
        return;
    }
    if (s->format == d->format && s->block_w == 1 && s->block_h == 1 && s->block_bytes <= 4 &&
        s->block_bytes != 0) {
        if (!copy_nearest(*s, sr, *d, dr)) {
            ctx->rax = kD3DERR_INVALIDCALL;
            return;
        }
        dirty_bump(*d);
        ctx->rax = kS_OK;
        return;
    }
    if (__atomic_fetch_add(&g_stretch_logged, 1, __ATOMIC_RELAXED) < 4) {
        char line[96];
        std::snprintf(line, sizeof(line), "StretchRect no-op src=%u dst=%u", s->format, d->format);
        trace_shim_msg("D3DRES.StretchRect", std::string(line));
    }
    ctx->rax = kS_OK;
}

void color_fill(CPUContext* ctx) noexcept {
    bump(35);
    Resource* s = find(ctx->rdx);
    if (s == nullptr || s->block_bytes == 0 || s->block_w > 1 || s->block_h > 1) {
        ctx->rax = (s == nullptr) ? kD3DERR_INVALIDCALL : kS_OK;
        return;
    }
    const uint32_t bpp = s->block_bytes;
    if (bpp > 4) {
        ctx->rax = kS_OK;
        return;
    }
    const uint32_t w = level_dim(s->width, 0);
    const uint32_t h = level_dim(s->height, 0);
    RectI rc{};
    if (!read_rect(ctx->r8, w, h, rc)) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    const Level& L = s->lv[0];
    const uint64_t off = s->data_offset + rect_offset(*s, L, rc);
    const uint32_t rw = static_cast<uint32_t>(rc.right - rc.left);
    const uint32_t rh = static_cast<uint32_t>(rc.bottom - rc.top);
    if (!in_bounds(*s, off, static_cast<uint64_t>(rw) * bpp) ||
        !in_bounds(*s, off + static_cast<uint64_t>(rh - 1) * L.pitch,
                   static_cast<uint64_t>(rw) * bpp)) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    const uint32_t color = static_cast<uint32_t>(ctx->r9);
    const uint32_t stride = static_cast<uint32_t>(rw) * bpp;
    uint8_t* base = s->storage->base + off;
    std::vector<uint8_t> row(static_cast<size_t>(stride));
    for (uint64_t x = 0; x < static_cast<uint64_t>(rw); ++x) {
        for (uint32_t b = 0; b < bpp; ++b) {
            row[static_cast<size_t>(x) * bpp + b] = static_cast<uint8_t>((color >> (8 * b)) & 0xFFu);
        }
    }
    for (uint32_t y = 0; y < rh; ++y) {
        std::memcpy(base + static_cast<uint64_t>(y) * L.pitch, row.data(), stride);
    }
    dirty_bump(*s);
    ctx->rax = kS_OK;
}

// ---- render target bookkeeping -------------------------------------------

std::atomic<uint64_t> g_rt[4];
std::atomic<uint64_t> g_depth{0};

uint64_t get_or_create_backbuffer(uint32_t width, uint32_t height, uint32_t format) noexcept;

uint64_t default_render_target() noexcept {
    static std::atomic<uint64_t> cached{0};
    uint64_t va = cached.load(std::memory_order_relaxed);
    if (va == 0) {
        // D3D9's default render target 0 IS the back buffer. A separate surface meant
        // anything drawn to it was never presented.
        va = get_or_create_backbuffer(outlast::shims::render_size().w,
                                      outlast::shims::render_size().h, 21);
        cached.store(va, std::memory_order_relaxed);
    }
    return va;
}

// Read-only views for the draw recorder. No ref count changes.
uint64_t current_render_target(uint32_t index) noexcept {
    if (index >= 4) {
        return 0;
    }
    uint64_t va = g_rt[index].load(std::memory_order_acquire);
    if (va == 0) {
        va = default_render_target();
    }
    return va;
}

uint64_t current_depth_stencil() noexcept {
    return g_depth.load(std::memory_order_acquire);
}

void set_render_target(CPUContext* ctx) noexcept {
    bump(37);
    const uint32_t index = static_cast<uint32_t>(ctx->rdx);
    if (index >= 4) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    g_rt[index].store(ctx->r8, std::memory_order_release);
    if (index == 0 && ctx->r8 != 0) {
        Resource* r = find(ctx->r8);
        if (r != nullptr && r->width > 0 && r->height > 0) {
            d3d9::device_reset_viewport(r->width, r->height);
        }
    }
    ctx->rax = kS_OK;
}

void get_render_target(CPUContext* ctx) noexcept {
    bump(38);
    const uint32_t index = static_cast<uint32_t>(ctx->rdx);
    if (ctx->r8 == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    uint64_t va = (index < 4) ? g_rt[index].load(std::memory_order_acquire) : 0;
    if (va == 0 && index == 0) {
        va = default_render_target();
    }
    if (va == 0) {
        write_u64(ctx->r8, 0);
        ctx->rax = 0x88760866U;  // D3DERR_NOTFOUND
        return;
    }
    Resource* r = find(va);
    if (r != nullptr) {
        (void)r->ref.fetch_add(1, std::memory_order_acq_rel);
    }
    write_u64(ctx->r8, va);
    ctx->rax = (va != 0) ? kS_OK : kD3DERR_INVALIDCALL;
}

void set_depth_stencil_surface(CPUContext* ctx) noexcept {
    bump(39);
    g_depth.store(ctx->rdx, std::memory_order_release);
    ctx->rax = kS_OK;
}

void get_depth_stencil_surface(CPUContext* ctx) noexcept {
    bump(40);
    if (ctx->rdx == 0) {
        ctx->rax = kD3DERR_INVALIDCALL;
        return;
    }
    const uint64_t va = g_depth.load(std::memory_order_acquire);
    Resource* r = find(va);
    if (r != nullptr) {
        (void)r->ref.fetch_add(1, std::memory_order_acq_rel);
    }
    write_u64(ctx->rdx, va);
    ctx->rax = kS_OK;
}

// ---- renderer accessors ---------------------------------------------------

void set_readback_hook(ReadbackFn fn) noexcept {
    g_readback_hook.store(fn, std::memory_order_release);
}

uint64_t get_or_create_backbuffer(uint32_t width, uint32_t height, uint32_t format) noexcept {
    static Resource* cached = nullptr;
    if (width == 0) width = outlast::shims::render_size().w;
    if (height == 0) height = outlast::shims::render_size().h;
    const uint64_t dev = g_last_device.load(std::memory_order_relaxed);
    // Real GetBackBuffer AddRefs; the game Releases. Keep one permanent ref of our
    // own so the surface is never destroyed under the cached pointer.
    if (cached != nullptr && cached->width == width && cached->height == height &&
        cached->format == format) {
        if (cached->device == 0 && dev != 0) cached->device = dev;
        cached->ref.fetch_add(1, std::memory_order_acq_rel);
        return reinterpret_cast<uint64_t>(cached);
    }
    Resource* r = create_surface_object(dev, width, height, format, 1 /* D3DUSAGE_RENDERTARGET */,
                                        0 /* D3DPOOL_DEFAULT */);
    if (r == nullptr) {
        return cached != nullptr ? reinterpret_cast<uint64_t>(cached) : 0;
    }
    r->ref.fetch_add(1, std::memory_order_acq_rel);  // permanent ref (cache)
    r->ref.fetch_add(1, std::memory_order_acq_rel);  // ref for this caller
    cached = r;
    return reinterpret_cast<uint64_t>(r);
}

bool lookup(uint64_t object_va, ResourceView* out) noexcept {
    Resource* r = find(object_va);
    if (r == nullptr) {
        return false;
    }
    if (out != nullptr) {
        ResourceView v{};
        v.kind = r->kind;
        v.format = r->format;
        v.usage = r->usage;
        v.pool = r->pool;
        v.fvf = r->fvf;
        v.width = r->width;
        v.height = r->height;
        v.depth = r->depth;
        v.levels = r->levels;
        v.faces = r->faces;
        v.block_bytes = r->block_bytes;
        v.block_w = r->block_w;
        v.block_h = r->block_h;
        v.size_bytes = r->data_size;
        v.dirty_generation = r->dirty.load(std::memory_order_relaxed);
        v.cpu_generation = r->cpu_gen.load(std::memory_order_relaxed);
        v.container = reinterpret_cast<uint64_t>(r->container);
        v.device = r->device;
        if (r->storage) {
            v.data = r->storage->base + r->data_offset;
        }
        if (!r->code.empty()) {
            v.code = r->code.data();
            v.code_size = r->code.size();
            v.code_hash = r->hash;
            v.shader_version = r->code_version;
            if (r->kind == Kind::VertexDeclaration) {
                v.element_count = r->code.size() / 8;
            }
        }
        *out = v;
    }
    return true;
}

uint32_t level_pitch(uint64_t object_va, uint32_t face, uint32_t level) noexcept {
    Resource* r = find(object_va);
    if (r == nullptr || face >= r->faces || level >= r->levels) {
        return 0;
    }
    return r->lv[static_cast<size_t>(face) * r->levels + level].pitch;
}

uint64_t level_size(uint64_t object_va, uint32_t face, uint32_t level) noexcept {
    Resource* r = find(object_va);
    if (r == nullptr || face >= r->faces || level >= r->levels) {
        return 0;
    }
    return r->lv[static_cast<size_t>(face) * r->levels + level].size;
}

const uint8_t* level_data(uint64_t object_va, uint32_t face, uint32_t level) noexcept {
    Resource* r = find(object_va);
    if (r == nullptr || face >= r->faces || level >= r->levels || !r->storage) {
        return nullptr;
    }
    const Level& L = r->lv[static_cast<size_t>(face) * r->levels + level];
    return r->storage->base + r->data_offset + L.offset;
}

uint32_t dirty_generation(uint64_t object_va) noexcept {
    Resource* r = find(object_va);
    return (r != nullptr) ? r->dirty.load(std::memory_order_relaxed) : 0;
}

// One trace line with the per-type create counts and the bytes allocated.
void dump_calls() noexcept {
    char buf[320];
    std::snprintf(buf, sizeof(buf),
                  "tex=%u cube=%u vol=%u vb=%u ib=%u surf=%u vdecl=%u vsh=%u psh=%u "
                  "bytes=%llu calls=%llu locks=%u copies=%u",
                  g_created[3].load(std::memory_order_relaxed),
                  g_created[5].load(std::memory_order_relaxed),
                  g_created[4].load(std::memory_order_relaxed),
                  g_created[6].load(std::memory_order_relaxed),
                  g_created[7].load(std::memory_order_relaxed),
                  g_created[1].load(std::memory_order_relaxed),
                  g_created[8].load(std::memory_order_relaxed),
                  g_created[9].load(std::memory_order_relaxed),
                  g_created[10].load(std::memory_order_relaxed),
                  static_cast<unsigned long long>(g_bytes.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(g_total_calls.load(std::memory_order_relaxed)),
                  g_calls[19].load(std::memory_order_relaxed) +
                      g_calls[11].load(std::memory_order_relaxed) +
                      g_calls[13].load(std::memory_order_relaxed),
                  g_calls[30].load(std::memory_order_relaxed) +
                      g_calls[31].load(std::memory_order_relaxed) +
                      g_calls[32].load(std::memory_order_relaxed) +
                      g_calls[34].load(std::memory_order_relaxed) +
                      g_calls[35].load(std::memory_order_relaxed));
    std::string line(buf);
    trace_shim_msg("D3DRES", line);
}

}  // namespace outlast::shims::d3d9res

extern "C" void outlast_dump_d3d_res_calls() noexcept {
    outlast::shims::d3d9res::dump_calls();
}
