#pragma once
#include <atomic>
#include <initializer_list>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <sys/mman.h>

namespace outlast {

constexpr uint64_t OL_IMAGE_BASE = 0x140000000ULL;
constexpr size_t OL_DEFAULT_IMAGE_SPAN = 0x10000000ULL;  // 256 MiB covers full OLGame.exe sections & .bss

struct alignas(16) XMMReg {
    union {
        uint8_t u8[16];
        uint16_t u16[8];
        uint32_t u32[4];
        uint64_t u64[2];
        float f32[4];
        double f64[2];
    };
};

// x86_64 architectural state passed to every lifted function (Win64 ABI).
struct alignas(64) CPUContext {
    // General-purpose 64-bit registers
    uint64_t rax = 0;
    uint64_t rcx = 0;
    uint64_t rdx = 0;
    uint64_t rbx = 0;
    uint64_t rsp = 0;
    uint64_t rbp = 0;
    uint64_t rsi = 0;
    uint64_t rdi = 0;
    uint64_t r8  = 0;
    uint64_t r9  = 0;
    uint64_t r10 = 0;
    uint64_t r11 = 0;
    uint64_t r12 = 0;
    uint64_t r13 = 0;
    uint64_t r14 = 0;
    uint64_t r15 = 0;

    uint64_t rip = 0;
    uint64_t rflags = 0x202ULL;

    // Fast scalar condition flags (materialized into rflags on demand)
    uint8_t cf = 0;
    uint8_t zf = 0;
    uint8_t sf = 0;
    uint8_t of = 0;
    uint8_t pf = 0;
    uint8_t df = 0;

    uint32_t mxcsr = 0x1F80U;
    uint64_t gs_base = 0;
    uint64_t fs_base = 0;

    XMMReg xmm[16]{};

    // Per-context L1 direct-mapped indirect-call cache (no thread_local / emulated TLS).
    struct CallCacheEntry {
        uint64_t va = 0;
        void (*fn)(CPUContext*) = nullptr;
    };
    static constexpr size_t kCallCacheSize = 256;  // 4 KiB, fits in L1D
    CallCacheEntry call_cache[kCallCacheSize]{};

    inline void update_flags_sub64(uint64_t a, uint64_t b, uint64_t res) noexcept {
        cf = (a < b) ? 1 : 0;
        zf = (res == 0) ? 1 : 0;
        sf = static_cast<uint8_t>((res >> 63) & 1U);
        of = static_cast<uint8_t>((((a ^ b) & (a ^ res)) >> 63) & 1U);
    }

    inline void update_flags_add64(uint64_t a, uint64_t b, uint64_t res) noexcept {
        cf = (res < a) ? 1 : 0;
        zf = (res == 0) ? 1 : 0;
        sf = static_cast<uint8_t>((res >> 63) & 1U);
        of = static_cast<uint8_t>((((~(a ^ b)) & (a ^ res)) >> 63) & 1U);
    }

    inline void update_flags_logic64(uint64_t res) noexcept {
        cf = 0;
        of = 0;
        zf = (res == 0) ? 1 : 0;
        sf = static_cast<uint8_t>((res >> 63) & 1U);
    }

    static inline uint64_t width_mask(unsigned bits) noexcept {
        return (bits >= 64) ? ~0ULL : ((1ULL << bits) - 1ULL);
    }

    static inline uint8_t calc_pf(uint64_t res) noexcept {
        return static_cast<uint8_t>((__builtin_parity(static_cast<unsigned>(res & 0xFFU)) ^ 1) & 1);
    }

    inline void update_flags_sub(uint64_t a, uint64_t b, uint64_t res, unsigned bits) noexcept {
        const uint64_t mask = width_mask(bits);
        const unsigned shift = bits - 1U;
        a &= mask;
        b &= mask;
        res &= mask;
        cf = (a < b) ? 1 : 0;
        zf = (res == 0) ? 1 : 0;
        sf = static_cast<uint8_t>((res >> shift) & 1U);
        of = static_cast<uint8_t>((((a ^ b) & (a ^ res)) >> shift) & 1U);
        pf = calc_pf(res);
    }

    inline void update_flags_sbb(uint64_t a, uint64_t b, uint64_t c, uint64_t res, unsigned bits) noexcept {
        const uint64_t mask = width_mask(bits);
        const unsigned shift = bits - 1U;
        a &= mask;
        b &= mask;
        res &= mask;
        cf = (c ? (a <= b) : (a < b)) ? 1 : 0;
        zf = (res == 0) ? 1 : 0;
        sf = static_cast<uint8_t>((res >> shift) & 1U);
        of = static_cast<uint8_t>((((a ^ b) & (a ^ res)) >> shift) & 1U);
        pf = calc_pf(res);
    }

    inline void update_flags_add(uint64_t a, uint64_t b, uint64_t res, unsigned bits) noexcept {
        const uint64_t mask = width_mask(bits);
        const unsigned shift = bits - 1U;
        a &= mask;
        b &= mask;
        res &= mask;
        cf = (res < a) ? 1 : 0;
        zf = (res == 0) ? 1 : 0;
        sf = static_cast<uint8_t>((res >> shift) & 1U);
        of = static_cast<uint8_t>((((~(a ^ b)) & (a ^ res)) >> shift) & 1U);
        pf = calc_pf(res);
    }

    inline void update_flags_adc(uint64_t a, uint64_t b, uint64_t c, uint64_t res, unsigned bits) noexcept {
        const uint64_t mask = width_mask(bits);
        const unsigned shift = bits - 1U;
        a &= mask;
        b &= mask;
        res &= mask;
        cf = (c ? (res <= a) : (res < a)) ? 1 : 0;
        zf = (res == 0) ? 1 : 0;
        sf = static_cast<uint8_t>((res >> shift) & 1U);
        of = static_cast<uint8_t>((((~(a ^ b)) & (a ^ res)) >> shift) & 1U);
        pf = calc_pf(res);
    }

    inline void update_flags_logic(uint64_t res, unsigned bits) noexcept {
        const uint64_t mask = width_mask(bits);
        const unsigned shift = bits - 1U;
        res &= mask;
        cf = 0;
        of = 0;
        zf = (res == 0) ? 1 : 0;
        sf = static_cast<uint8_t>((res >> shift) & 1U);
        pf = calc_pf(res);
    }

    inline void update_flags_inc(uint64_t a, uint64_t res, unsigned bits) noexcept {
        const uint64_t mask = width_mask(bits);
        const unsigned shift = bits - 1U;
        a &= mask;
        res &= mask;
        zf = (res == 0) ? 1 : 0;
        sf = static_cast<uint8_t>((res >> shift) & 1U);
        of = static_cast<uint8_t>((((~(a ^ 1ULL)) & (a ^ res)) >> shift) & 1U);
        pf = calc_pf(res);
    }

    inline void update_flags_dec(uint64_t a, uint64_t res, unsigned bits) noexcept {
        const uint64_t mask = width_mask(bits);
        const unsigned shift = bits - 1U;
        a &= mask;
        res &= mask;
        zf = (res == 0) ? 1 : 0;
        sf = static_cast<uint8_t>((res >> shift) & 1U);
        of = static_cast<uint8_t>((((a ^ 1ULL) & (a ^ res)) >> shift) & 1U);
        pf = calc_pf(res);
    }

    // No-parity variants used when PF is provably dead in the current basic block.
    inline void update_flags_sub_nopf(uint64_t a, uint64_t b, uint64_t res, unsigned bits) noexcept {
        const uint64_t mask = width_mask(bits);
        const unsigned shift = bits - 1U;
        a &= mask; b &= mask; res &= mask;
        cf = (a < b) ? 1 : 0;
        zf = (res == 0) ? 1 : 0;
        sf = static_cast<uint8_t>((res >> shift) & 1U);
        of = static_cast<uint8_t>((((a ^ b) & (a ^ res)) >> shift) & 1U);
    }

    inline void update_flags_add_nopf(uint64_t a, uint64_t b, uint64_t res, unsigned bits) noexcept {
        const uint64_t mask = width_mask(bits);
        const unsigned shift = bits - 1U;
        a &= mask; b &= mask; res &= mask;
        cf = (res < a) ? 1 : 0;
        zf = (res == 0) ? 1 : 0;
        sf = static_cast<uint8_t>((res >> shift) & 1U);
        of = static_cast<uint8_t>((((~(a ^ b)) & (a ^ res)) >> shift) & 1U);
    }

    inline void update_flags_logic_nopf(uint64_t res, unsigned bits) noexcept {
        const uint64_t mask = width_mask(bits);
        const unsigned shift = bits - 1U;
        res &= mask;
        cf = 0; of = 0;
        zf = (res == 0) ? 1 : 0;
        sf = static_cast<uint8_t>((res >> shift) & 1U);
    }

    inline void update_flags_inc_nopf(uint64_t a, uint64_t res, unsigned bits) noexcept {
        const uint64_t mask = width_mask(bits);
        const unsigned shift = bits - 1U;
        a &= mask; res &= mask;
        zf = (res == 0) ? 1 : 0;
        sf = static_cast<uint8_t>((res >> shift) & 1U);
        of = static_cast<uint8_t>((((~(a ^ 1ULL)) & (a ^ res)) >> shift) & 1U);
    }

    inline void update_flags_dec_nopf(uint64_t a, uint64_t res, unsigned bits) noexcept {
        const uint64_t mask = width_mask(bits);
        const unsigned shift = bits - 1U;
        a &= mask; res &= mask;
        zf = (res == 0) ? 1 : 0;
        sf = static_cast<uint8_t>((res >> shift) & 1U);
        of = static_cast<uint8_t>((((a ^ 1ULL) & (a ^ res)) >> shift) & 1U);
    }

    inline void update_flags_adc_nopf(uint64_t a, uint64_t b, uint64_t c, uint64_t res, unsigned bits) noexcept {
        const uint64_t mask = width_mask(bits);
        const unsigned shift = bits - 1U;
        a &= mask; b &= mask; res &= mask;
        cf = (c ? (res <= a) : (res < a)) ? 1 : 0;
        zf = (res == 0) ? 1 : 0;
        sf = static_cast<uint8_t>((res >> shift) & 1U);
        of = static_cast<uint8_t>((((~(a ^ b)) & (a ^ res)) >> shift) & 1U);
    }

    inline void update_flags_sbb_nopf(uint64_t a, uint64_t b, uint64_t c, uint64_t res, unsigned bits) noexcept {
        const uint64_t mask = width_mask(bits);
        const unsigned shift = bits - 1U;
        a &= mask; b &= mask; res &= mask;
        cf = (c ? (a <= b) : (a < b)) ? 1 : 0;
        zf = (res == 0) ? 1 : 0;
        sf = static_cast<uint8_t>((res >> shift) & 1U);
        of = static_cast<uint8_t>((((a ^ b) & (a ^ res)) >> shift) & 1U);
    }
};

// Flat virtual memory base mapping OLGame.exe sections starting at OL_IMAGE_BASE (0x140000000).
inline uint8_t* g_mem_base = nullptr;
inline size_t g_mem_span = 0;
inline uint8_t* g_teb_base = nullptr;
inline thread_local uint8_t* g_tls_teb_base = nullptr;

inline bool init_virtual_memory(size_t span = OL_DEFAULT_IMAGE_SPAN) noexcept {
    if (g_mem_base != nullptr) {
        return true;
    }
    void* mem = ::mmap(nullptr, span, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) {
        return false;
    }
    g_mem_base = static_cast<uint8_t*>(mem);
    g_mem_span = span;
    return true;
}

inline void shutdown_virtual_memory() noexcept {
    if (g_mem_base != nullptr) {
        ::munmap(g_mem_base, g_mem_span);
        g_mem_base = nullptr;
        g_mem_span = 0;
    }
}

// Out-of-line TEB lookup so thread_local g_tls_teb_base (__emutls_get_address on API 28)
// is never inlined into hot memory translation paths or forcing caller-saved spills.
__attribute__((noinline, cold)) inline uint8_t* mem_translate_teb_slow(uint64_t va) noexcept {
    uint8_t* teb = (g_tls_teb_base != nullptr) ? g_tls_teb_base : g_teb_base;
    if (teb != nullptr) {
        return teb + va;
    }
    return reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(va));
}

// Translates a guest virtual address into a host pointer.
// Addresses within [OL_IMAGE_BASE, OL_IMAGE_BASE + g_mem_span) map into g_mem_base;
// native heap/stack/shim pointers pass through directly.
inline uint8_t* mem_translate(uint64_t va) noexcept {
    const uint64_t off = va - OL_IMAGE_BASE;
    if (__builtin_expect(off < g_mem_span, 1)) {
        return g_mem_base + off;
    }
    if (__builtin_expect(va < 0x2000ULL, 0)) {
        return mem_translate_teb_slow(va);
    }
    return reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(va));
}

// Fast direct accessors for thread-local stack memory ([rsp+disp]):
// native stack pointers never require mem_translate or TSO acquire/release barriers.
template <typename T>
inline T stack_read(uint64_t va) noexcept {
    T val{};
    std::memcpy(&val, reinterpret_cast<const void*>(static_cast<uintptr_t>(va)), sizeof(T));
    return val;
}

template <typename T>
inline void stack_write(uint64_t va, const T& val) noexcept {
    std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(va)), &val, sizeof(T));
}

// Fast direct loader for compile-time-proven read-only PE sections (.text, .rdata):
// constant offset within g_mem_base, immutable after image load, so no mem_translate
// range check, no alignment branch, and no acquire barrier are needed.
template <typename T>
inline T mem_read_img_ro(uint64_t img_offset) noexcept {
    T val{};
    std::memcpy(&val, g_mem_base + img_offset, sizeof(T));
    return val;
}

// Fast direct accessors for RIP-relative writable PE image globals (.data, .bss) whose
// alignment is proven at compile time: skips mem_translate range check & runtime alignment branch.
template <typename T>
inline T mem_read_img_rw_aligned(uint64_t img_offset) noexcept {
    uint8_t* p = g_mem_base + img_offset;
#if OUTLAST_TSO
    if constexpr (sizeof(T) == 1 || sizeof(T) == 2 || sizeof(T) == 4 || sizeof(T) == 8) {
        using U = typename tso_uint<sizeof(T)>::type;
        const U u = __atomic_load_n(reinterpret_cast<const U*>(p), __ATOMIC_ACQUIRE);
        T val{};
        std::memcpy(&val, &u, sizeof(T));
        return val;
    }
#endif
    T val{};
    std::memcpy(&val, p, sizeof(T));
    return val;
}

template <typename T>
inline void mem_write_img_rw_aligned(uint64_t img_offset, const T& val) noexcept {
    uint8_t* p = g_mem_base + img_offset;
#if OUTLAST_TSO
    if constexpr (sizeof(T) == 1 || sizeof(T) == 2 || sizeof(T) == 4 || sizeof(T) == 8) {
        using U = typename tso_uint<sizeof(T)>::type;
        U u;
        std::memcpy(&u, &val, sizeof(T));
        __atomic_store_n(reinterpret_cast<U*>(p), u, __ATOMIC_RELEASE);
        return;
    }
#endif
    std::memcpy(p, &val, sizeof(T));
}

// Optional full memory barrier for experimental OUTLAST_TSO=0 + OUTLAST_TSO_SYNC_FENCE=1 testing.
#ifndef OUTLAST_TSO_SYNC_FENCE
#define OUTLAST_TSO_SYNC_FENCE 0
#endif

inline void tso_sync_fence() noexcept {
#if OUTLAST_TSO_SYNC_FENCE
    std::atomic_thread_fence(std::memory_order_seq_cst);
#endif
}

// x86 is TSO (stores/loads are not reordered with their own kind); ARM64 is weakly
// ordered. UE3's lock-free queues rely on TSO, so guest data accesses use acquire loads
// and release stores when naturally aligned (x86 guarantees atomicity there too).
// Stack traffic (push/pop/call/ret) and 16-byte SSE accesses use the plain forms.
// Set -DOUTLAST_TSO=0 to disable.
#ifndef OUTLAST_TSO
#define OUTLAST_TSO 1
#endif

template <size_t N> struct tso_uint;
template <> struct tso_uint<1> { using type = uint8_t; };
template <> struct tso_uint<2> { using type = uint16_t; };
template <> struct tso_uint<4> { using type = uint32_t; };
template <> struct tso_uint<8> { using type = uint64_t; };

template <typename T>
inline T mem_read_plain(uint64_t va) noexcept {
    T val{};
    std::memcpy(&val, mem_translate(va), sizeof(T));
    return val;
}

template <typename T>
inline void mem_write_plain(uint64_t va, const T& val) noexcept {
    std::memcpy(mem_translate(va), &val, sizeof(T));
}

// Relaxed accesses for FAST_TSO functions: no acquire/release barriers, but a relaxed atomic
// load/store can never be hoisted out of a polling loop or merged by the compiler (plain memcpy
// could, which turns a spin-wait on another thread's flag into an infinite loop).
template <typename T>
inline T mem_read_relaxed(uint64_t va) noexcept {
    if constexpr (sizeof(T) == 1 || sizeof(T) == 2 || sizeof(T) == 4 || sizeof(T) == 8) {
        uint8_t* p = mem_translate(va);
        if ((reinterpret_cast<uintptr_t>(p) & (sizeof(T) - 1)) == 0) {
            using U = typename tso_uint<sizeof(T)>::type;
            const U u = __atomic_load_n(reinterpret_cast<const U*>(p), __ATOMIC_RELAXED);
            T val{};
            std::memcpy(&val, &u, sizeof(T));
            return val;
        }
    }
    return mem_read_plain<T>(va);
}

template <typename T>
inline void mem_write_relaxed(uint64_t va, const T& val) noexcept {
    if constexpr (sizeof(T) == 1 || sizeof(T) == 2 || sizeof(T) == 4 || sizeof(T) == 8) {
        uint8_t* p = mem_translate(va);
        if ((reinterpret_cast<uintptr_t>(p) & (sizeof(T) - 1)) == 0) {
            using U = typename tso_uint<sizeof(T)>::type;
            U u;
            std::memcpy(&u, &val, sizeof(T));
            __atomic_store_n(reinterpret_cast<U*>(p), u, __ATOMIC_RELAXED);
            return;
        }
    }
    mem_write_plain<T>(va, val);
}

template <typename T>
inline T mem_read(uint64_t va) noexcept {
#if OUTLAST_TSO
    if constexpr (sizeof(T) == 1 || sizeof(T) == 2 || sizeof(T) == 4 || sizeof(T) == 8) {
        uint8_t* p = mem_translate(va);
        if ((reinterpret_cast<uintptr_t>(p) & (sizeof(T) - 1)) == 0) {
            using U = typename tso_uint<sizeof(T)>::type;
            const U u = __atomic_load_n(reinterpret_cast<const U*>(p), __ATOMIC_ACQUIRE);
            T val{};
            std::memcpy(&val, &u, sizeof(T));
            return val;
        }
    }
#endif
    return mem_read_plain<T>(va);
}

template <typename T>
inline void mem_write(uint64_t va, const T& val) noexcept {
#if OUTLAST_TSO
    if constexpr (sizeof(T) == 1 || sizeof(T) == 2 || sizeof(T) == 4 || sizeof(T) == 8) {
        uint8_t* p = mem_translate(va);
        if ((reinterpret_cast<uintptr_t>(p) & (sizeof(T) - 1)) == 0) {
            using U = typename tso_uint<sizeof(T)>::type;
            U u;
            std::memcpy(&u, &val, sizeof(T));
            __atomic_store_n(reinterpret_cast<U*>(p), u, __ATOMIC_RELEASE);
            return;
        }
    }
#endif
    mem_write_plain<T>(va, val);
}

// Runtime indirect call dispatch table for UE3 vtable jumps & function pointers.
using LiftedFunc = void (*)(CPUContext*);

class FuncDispatchTable {
public:
    static constexpr size_t kTableCapacity = 262144;  // 2^18 slots (>2x 127,889 functions)
    static constexpr size_t kIndexMask = kTableCapacity - 1;

    struct Slot {
        uint64_t va;
        LiftedFunc fn;
    };

    inline void register_func(uint64_t va, LiftedFunc fn) noexcept {
        if (va == 0 || fn == nullptr) {
            return;
        }
        size_t idx = hash_va(va) & kIndexMask;
        for (size_t probe = 0; probe < kTableCapacity; ++probe) {
            Slot& s = slots_[(idx + probe) & kIndexMask];
            if (s.va == 0 || s.va == va) {
                s.va = va;
                s.fn = fn;
                return;
            }
        }
    }

    inline LiftedFunc lookup(uint64_t va) const noexcept {
        if (__builtin_expect(va == 0, 0)) {
            return nullptr;
        }
        return lookup_slow(va);
    }

    // Not noexcept: with --eh a called lifted function may throw GuestException.
    inline bool dispatch(uint64_t target_va, CPUContext* ctx) const {
        if (LiftedFunc fn = lookup(target_va)) {
            fn(ctx);
            return true;
        }
        return false;
    }

private:
    __attribute__((noinline)) LiftedFunc lookup_slow(uint64_t va) const noexcept {
        size_t idx = hash_va(va) & kIndexMask;
        for (size_t probe = 0; probe < kTableCapacity; ++probe) {
            const Slot& s = slots_[(idx + probe) & kIndexMask];
            if (s.va == va) {
                return s.fn;
            }
            if (s.va == 0) {
                return nullptr;
            }
        }
        return nullptr;
    }

    static inline size_t hash_va(uint64_t x) noexcept {
        x ^= x >> 33;
        x *= 0xff51afd7ed558ccdULL;
        x ^= x >> 33;
        return static_cast<size_t>(x);
    }

    Slot slots_[kTableCapacity]{};
};

inline FuncDispatchTable g_func_table;

inline void register_lifted_func(uint64_t va, LiftedFunc fn) noexcept {
    g_func_table.register_func(va, fn);
}

}  // namespace outlast

extern "C" void outlast_report_dispatch_miss(uint64_t target_va, uint64_t ret_va,
                                              uint64_t rcx_va, uint64_t rdx_va) __attribute__((weak));

namespace outlast {

// Global lock used for guest instructions with a LOCK prefix (keeps lifted atomics atomic).
inline std::atomic_flag g_x86_lock = ATOMIC_FLAG_INIT;
inline void x86_lock_acquire() noexcept { while (g_x86_lock.test_and_set(std::memory_order_acquire)) {} }
inline void x86_lock_release() noexcept { g_x86_lock.clear(std::memory_order_release); }

bool probe_hit(uint64_t addr) noexcept;
void probe(uint64_t addr, CPUContext* ctx, std::initializer_list<uint64_t> mem_addrs) noexcept;

__attribute__((noinline)) inline bool dispatch_indirect_call_miss(uint64_t target_va, CPUContext* ctx) {
    if (outlast_report_dispatch_miss) {
        outlast_report_dispatch_miss(target_va,
                                     (ctx != nullptr && ctx->rsp != 0) ? mem_read<uint64_t>(ctx->rsp) : 0ULL,
                                     (ctx != nullptr) ? ctx->rcx : 0ULL,
                                     (ctx != nullptr) ? ctx->rdx : 0ULL);
    }
    if (ctx != nullptr) {
        ctx->rsp += 8;
    }
    return false;
}

// Per-CPUContext L1 direct-mapped call cache (no thread_local / emulated TLS).
#ifndef OUTLAST_CALL_CACHE
#define OUTLAST_CALL_CACHE 1
#endif

inline bool dispatch_indirect_call(uint64_t target_va, CPUContext* ctx) {
#if OUTLAST_CALL_CACHE
    if (__builtin_expect(ctx != nullptr && target_va != 0, 1)) {
        const size_t slot = ((target_va >> 4) ^ (target_va >> 12)) & (CPUContext::kCallCacheSize - 1);
        auto& entry = ctx->call_cache[slot];
        if (__builtin_expect(entry.va == target_va && entry.fn != nullptr, 1)) {
            entry.fn(ctx);
            return true;
        }
        if (LiftedFunc fn = g_func_table.lookup(target_va)) {
            entry.va = target_va;
            entry.fn = fn;
            fn(ctx);
            return true;
        }
        return dispatch_indirect_call_miss(target_va, ctx);
    }
#endif
    if (__builtin_expect(g_func_table.dispatch(target_va, ctx), 1)) {
        return true;
    }
    return dispatch_indirect_call_miss(target_va, ctx);
}

}  // namespace outlast
