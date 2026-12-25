#include "../runtime/guest_exception.h"
#include "shim_registry.h"
#include "win64_abi.h"

#include <algorithm>
#include <unistd.h>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <cwchar>
#include <mutex>
#include <string>
#include <utility>
#include <vector>
#ifdef __ANDROID__
#include <android/log.h>
#endif

namespace outlast::shims::msvcr100 {

namespace {

inline double arg_xmm0_f64(const CPUContext* ctx) noexcept {
    return ctx->xmm[0].f64[0];
}
inline float arg_xmm0_f32(const CPUContext* ctx) noexcept {
    return ctx->xmm[0].f32[0];
}
inline double arg_xmm1_f64(const CPUContext* ctx) noexcept {
    return ctx->xmm[1].f64[0];
}
inline float arg_xmm1_f32(const CPUContext* ctx) noexcept {
    return ctx->xmm[1].f32[0];
}

void stub_zero(CPUContext* ctx) noexcept { ctx->rax = 0; }

// Named "return 0" stub: counts calls and logs on calls 1, 2, 4, 8, ... (see STUBS.md).
const char* const* g_stub_names = nullptr;
std::atomic<uint32_t> g_stub_hits[128];
template <size_t I>
void stub_zero_named(CPUContext* ctx) noexcept {
    ctx->rax = 0;
    const uint32_t n = g_stub_hits[I].fetch_add(1, std::memory_order_relaxed) + 1;
    if ((n & (n - 1)) == 0) {
        trace_shim_msg("STUB HIT", std::string(g_stub_names ? g_stub_names[I] : "?") + " x" + std::to_string(n));
    }
}

// ---- Real number parsing / small CRT helpers (these used to be "return 0" stubs, which broke every ini value) ----
// Wide text is converted to ASCII one-to-one so end-pointer offsets stay valid.
std::string wide_to_ascii(uint64_t va) {
    std::string out;
    if (va == 0) return out;
    for (size_t i = 0; i < 1024; ++i) {
        const uint16_t ch = mem_read<uint16_t>(va + i * 2);
        if (ch == 0) break;
        out.push_back(ch < 0x80 ? static_cast<char>(ch) : '?');
    }
    return out;
}

inline void set_end_ptr_wide(uint64_t end_va, uint64_t start_va, const std::string& s, const char* end) {
    if (end_va != 0) mem_write<uint64_t>(end_va, start_va + 2ULL * static_cast<uint64_t>(end - s.c_str()));
}
inline void set_end_ptr_narrow(uint64_t end_va, uint64_t start_va, const char* start, const char* end) {
    if (end_va != 0) mem_write<uint64_t>(end_va, start_va + static_cast<uint64_t>(end - start));
}

void crt_wtoi(CPUContext* ctx) noexcept {
    const std::string s = wide_to_ascii(ctx->rcx);
    ctx->rax = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(std::strtol(s.c_str(), nullptr, 10))));
}
void crt_wtoi64(CPUContext* ctx) noexcept {
    const std::string s = wide_to_ascii(ctx->rcx);
    ctx->rax = static_cast<uint64_t>(std::strtoll(s.c_str(), nullptr, 10));
}
void crt_wtof(CPUContext* ctx) noexcept {
    const std::string s = wide_to_ascii(ctx->rcx);
    ctx->xmm[0].f64[0] = std::strtod(s.c_str(), nullptr);
}
void crt_wcstod(CPUContext* ctx) noexcept {
    const std::string s = wide_to_ascii(ctx->rcx);
    char* end = nullptr;
    const double v = std::strtod(s.c_str(), &end);
    set_end_ptr_wide(ctx->rdx, ctx->rcx, s, end);
    ctx->xmm[0].f64[0] = v;
}
void crt_wcstoul(CPUContext* ctx) noexcept {  // Windows long is 32-bit
    const std::string s = wide_to_ascii(ctx->rcx);
    char* end = nullptr;
    const unsigned long long v = std::strtoull(s.c_str(), &end, static_cast<int>(ctx->r8));
    set_end_ptr_wide(ctx->rdx, ctx->rcx, s, end);
    ctx->rax = std::min<unsigned long long>(v, 0xFFFFFFFFULL);
}
void crt_wcstoui64(CPUContext* ctx) noexcept {
    const std::string s = wide_to_ascii(ctx->rcx);
    char* end = nullptr;
    const unsigned long long v = std::strtoull(s.c_str(), &end, static_cast<int>(ctx->r8));
    set_end_ptr_wide(ctx->rdx, ctx->rcx, s, end);
    ctx->rax = v;
}
void crt_strtol(CPUContext* ctx) noexcept {
    const char* s = reinterpret_cast<const char*>(mem_translate(ctx->rcx));
    char* end = nullptr;
    const long long v = std::strtoll(s, &end, static_cast<int>(ctx->r8));
    set_end_ptr_narrow(ctx->rdx, ctx->rcx, s, end);
    const long long c = std::min<long long>(std::max<long long>(v, INT32_MIN), INT32_MAX);
    ctx->rax = static_cast<uint64_t>(static_cast<int64_t>(c));
}
void crt_strtoul(CPUContext* ctx) noexcept {
    const char* s = reinterpret_cast<const char*>(mem_translate(ctx->rcx));
    char* end = nullptr;
    const unsigned long long v = std::strtoull(s, &end, static_cast<int>(ctx->r8));
    set_end_ptr_narrow(ctx->rdx, ctx->rcx, s, end);
    ctx->rax = std::min<unsigned long long>(v, 0xFFFFFFFFULL);
}
void crt_strtoui64(CPUContext* ctx) noexcept {
    const char* s = reinterpret_cast<const char*>(mem_translate(ctx->rcx));
    char* end = nullptr;
    const unsigned long long v = std::strtoull(s, &end, static_cast<int>(ctx->r8));
    set_end_ptr_narrow(ctx->rdx, ctx->rcx, s, end);
    ctx->rax = v;
}
void crt_strtod(CPUContext* ctx) noexcept {
    const char* s = reinterpret_cast<const char*>(mem_translate(ctx->rcx));
    char* end = nullptr;
    const double v = std::strtod(s, &end);
    set_end_ptr_narrow(ctx->rdx, ctx->rcx, s, end);
    ctx->xmm[0].f64[0] = v;
}
void crt_strspn(CPUContext* ctx) noexcept {
    ctx->rax = std::strspn(reinterpret_cast<const char*>(mem_translate(ctx->rcx)),
                           reinterpret_cast<const char*>(mem_translate(ctx->rdx)));
}
void crt_strcspn(CPUContext* ctx) noexcept {
    ctx->rax = std::strcspn(reinterpret_cast<const char*>(mem_translate(ctx->rcx)),
                            reinterpret_cast<const char*>(mem_translate(ctx->rdx)));
}
void crt_modf(CPUContext* ctx) noexcept {  // double modf(double, double*)
    double ip = 0.0;
    const double frac = std::modf(ctx->xmm[0].f64[0], &ip);
    if (ctx->rcx != 0) mem_write<double>(ctx->rcx, ip);
    ctx->xmm[0].f64[0] = frac;
}
void crt_frexp(CPUContext* ctx) noexcept {  // double frexp(double, int*)
    int e = 0;
    const double m = std::frexp(ctx->xmm[0].f64[0], &e);
    if (ctx->rcx != 0) mem_write<int32_t>(ctx->rcx, e);
    ctx->xmm[0].f64[0] = m;
}
void crt_ldexp(CPUContext* ctx) noexcept {  // double ldexp(double, int)
    ctx->xmm[0].f64[0] = std::ldexp(ctx->xmm[0].f64[0], static_cast<int>(static_cast<int32_t>(ctx->rcx)));
}
void crt_isnan(CPUContext* ctx) noexcept { ctx->rax = std::isnan(ctx->xmm[0].f64[0]) ? 1 : 0; }
void crt_finite(CPUContext* ctx) noexcept { ctx->rax = std::isfinite(ctx->xmm[0].f64[0]) ? 1 : 0; }

// qsort with a guest comparator: run the guest function for every comparison.
struct QsortState {
    uint64_t cmp_va = 0;
    CPUContext base_ctx{};
    uint8_t* host_base = nullptr;
    uint64_t guest_base = 0;
};
thread_local QsortState t_qsort;

int qsort_trampoline(const void* a, const void* b) {
    const QsortState& st = t_qsort;
    CPUContext c = st.base_ctx;
    c.rsp = ((st.base_ctx.rsp - 1024) & ~0xFULL) - 8;
    mem_write<uint64_t>(c.rsp, 0ULL);  // fake return address
    c.rcx = st.guest_base + static_cast<uint64_t>(static_cast<const uint8_t*>(a) - st.host_base);
    c.rdx = st.guest_base + static_cast<uint64_t>(static_cast<const uint8_t*>(b) - st.host_base);
    (void)g_func_table.dispatch(st.cmp_va, &c);
    return static_cast<int32_t>(c.rax);
}

void crt_qsort(CPUContext* ctx) noexcept {  // (base, num, width, compare)
    const uint64_t num = ctx->rdx;
    const uint64_t width = ctx->r8;
    if (ctx->rcx == 0 || num < 2 || width == 0) return;
    QsortState saved = t_qsort;  // allow nesting
    t_qsort.cmp_va = ctx->r9;
    t_qsort.base_ctx = *ctx;
    t_qsort.guest_base = ctx->rcx;
    t_qsort.host_base = static_cast<uint8_t*>(mem_translate(ctx->rcx));
    std::qsort(t_qsort.host_base, static_cast<size_t>(num), static_cast<size_t>(width), &qsort_trampoline);
    t_qsort = saved;
}

// C++ throw. With --eh lifted code (OUTLAST_GUEST_EH) the phase 2 runtime finds
// the catch and throws GuestException through the lifted frames. Without it the
// old behaviour stays: log the throw and abort.
void CxxThrowException(CPUContext* ctx) {
    // Throws when a lifted function catches it; returns false otherwise.
    if (outlast::raise_guest_exception(ctx, ctx->rcx, ctx->rdx)) return;
    trace_shim_msg("_CxxThrowException",
                   "object=" + std::to_string(ctx->rcx) + " typeinfo=" + std::to_string(ctx->rdx) +
                       " from=" + std::to_string(mem_read<uint64_t>(ctx->rsp)));
    // Guest call chain: stack words that look like return addresses (preceded by a call instruction).
    std::string chain;
    int found = 0;
    for (uint64_t i = 0; i < 1024 && found < 40; ++i) {
        const uint64_t v = mem_read<uint64_t>(ctx->rsp + 8 * i);
        if (v < 0x140001000ULL || v >= 0x142000000ULL) continue;
        const uint8_t* p = mem_translate(v);
        if (p == nullptr) continue;
        if (p[-5] == 0xE8 || (p[-6] == 0xFF && p[-5] == 0x15) || (p[-2] == 0xFF && (p[-1] & 0x38) == 0x10)) {
            char hex[24];
            std::snprintf(hex, sizeof(hex), " 0x%llx", static_cast<unsigned long long>(v));
            chain += hex;
            ++found;
        }
    }
    trace_shim_msg("ThrowStack", chain);
    std::abort();
}
void stub_one(CPUContext* ctx) noexcept { ctx->rax = 1; }

}  // namespace

// Memory & allocation
void crt_malloc(CPUContext* ctx) noexcept {
    ctx->rax = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(
        std::malloc(static_cast<size_t>(ctx->rcx))));
}
void crt_calloc(CPUContext* ctx) noexcept {
    ctx->rax = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(
        std::calloc(static_cast<size_t>(ctx->rcx), static_cast<size_t>(ctx->rdx))));
}
void crt_realloc(CPUContext* ctx) noexcept {
    ctx->rax = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(
        std::realloc(mem_translate(ctx->rcx), static_cast<size_t>(ctx->rdx))));
}
void crt_free(CPUContext* ctx) noexcept {
    if (ctx->rcx != 0) {
        std::free(mem_translate(ctx->rcx));
    }
    ctx->rax = 0;
}
void crt_aligned_malloc(CPUContext* ctx) noexcept {
    const size_t size = static_cast<size_t>(ctx->rcx);
    const size_t align = std::max<size_t>(static_cast<size_t>(ctx->rdx), sizeof(void*));
    void* ptr = nullptr;
    if (::posix_memalign(&ptr, align, size) != 0) {
        ptr = nullptr;
    }
    ctx->rax = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ptr));
}
void crt_aligned_free(CPUContext* ctx) noexcept {
    if (ctx->rcx != 0) {
        std::free(mem_translate(ctx->rcx));
    }
    ctx->rax = 0;
}
void crt_memcpy(CPUContext* ctx) noexcept {
    void* dst = mem_translate(ctx->rcx);
    const void* src = mem_translate(ctx->rdx);
    if (dst != nullptr && src != nullptr && static_cast<int64_t>(ctx->r8) > 0) {
        std::memcpy(dst, src, static_cast<size_t>(ctx->r8));
    }
    ctx->rax = ctx->rcx;
}
void crt_memmove(CPUContext* ctx) noexcept {
    void* dst = mem_translate(ctx->rcx);
    const void* src = mem_translate(ctx->rdx);
    if (dst != nullptr && src != nullptr && static_cast<int64_t>(ctx->r8) > 0) {
        std::memmove(dst, src, static_cast<size_t>(ctx->r8));
    }
    ctx->rax = ctx->rcx;
}
void crt_memset(CPUContext* ctx) noexcept {
    void* dst = mem_translate(ctx->rcx);
    if (dst != nullptr && static_cast<int64_t>(ctx->r8) > 0) {
        std::memset(dst, static_cast<int>(ctx->rdx), static_cast<size_t>(ctx->r8));
    }
    ctx->rax = ctx->rcx;
}
void crt_memcmp(CPUContext* ctx) noexcept {
    const int r = std::memcmp(mem_translate(ctx->rcx), mem_translate(ctx->rdx), static_cast<size_t>(ctx->r8));
    ctx->rax = static_cast<uint64_t>(static_cast<int64_t>(r));
}

// String & conversion helpers
void crt_atoi(CPUContext* ctx) noexcept {
    ctx->rax = static_cast<uint64_t>(static_cast<int64_t>(
        std::atoi(reinterpret_cast<const char*>(mem_translate(ctx->rcx)))));
}
void crt_atof(CPUContext* ctx) noexcept {
    ctx->xmm[0].f64[0] = std::atof(reinterpret_cast<const char*>(mem_translate(ctx->rcx)));
}
void crt_strncmp(CPUContext* ctx) noexcept {
    const int r = std::strncmp(reinterpret_cast<const char*>(mem_translate(ctx->rcx)),
                               reinterpret_cast<const char*>(mem_translate(ctx->rdx)),
                               static_cast<size_t>(ctx->r8));
    ctx->rax = static_cast<uint64_t>(static_cast<int64_t>(r));
}
void crt_strchr(CPUContext* ctx) noexcept {
    const char* res = std::strchr(reinterpret_cast<const char*>(mem_translate(ctx->rcx)),
                                  static_cast<int>(ctx->rdx));
    ctx->rax = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(res));
}
void crt_strrchr(CPUContext* ctx) noexcept {
    const char* res = std::strrchr(reinterpret_cast<const char*>(mem_translate(ctx->rcx)),
                                   static_cast<int>(ctx->rdx));
    ctx->rax = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(res));
}
void crt_strstr(CPUContext* ctx) noexcept {
    const char* res = std::strstr(reinterpret_cast<const char*>(mem_translate(ctx->rcx)),
                                  reinterpret_cast<const char*>(mem_translate(ctx->rdx)));
    ctx->rax = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(res));
}
void crt_strdup(CPUContext* ctx) noexcept {
    const char* s = reinterpret_cast<const char*>(mem_translate(ctx->rcx));
    ctx->rax = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(::strdup(s)));
}
void crt_tolower(CPUContext* ctx) noexcept {
    ctx->rax = static_cast<uint64_t>(std::tolower(static_cast<int>(ctx->rcx)));
}
void crt_isdigit(CPUContext* ctx) noexcept {
    ctx->rax = static_cast<uint64_t>(std::isdigit(static_cast<int>(ctx->rcx)));
}
void crt_isspace(CPUContext* ctx) noexcept {
    ctx->rax = static_cast<uint64_t>(std::isspace(static_cast<int>(ctx->rcx)));
}
void crt_isxdigit(CPUContext* ctx) noexcept {
    ctx->rax = static_cast<uint64_t>(std::isxdigit(static_cast<int>(ctx->rcx)));
}

// Math (Win64 SSE ABI: args in xmm0/xmm1, return in xmm0)
void crt_sin(CPUContext* ctx) noexcept { ctx->xmm[0].f64[0] = std::sin(arg_xmm0_f64(ctx)); }
void crt_cos(CPUContext* ctx) noexcept { ctx->xmm[0].f64[0] = std::cos(arg_xmm0_f64(ctx)); }
void crt_tan(CPUContext* ctx) noexcept { ctx->xmm[0].f64[0] = std::tan(arg_xmm0_f64(ctx)); }
void crt_asin(CPUContext* ctx) noexcept { ctx->xmm[0].f64[0] = std::asin(arg_xmm0_f64(ctx)); }
void crt_acos(CPUContext* ctx) noexcept { ctx->xmm[0].f64[0] = std::acos(arg_xmm0_f64(ctx)); }
void crt_atan(CPUContext* ctx) noexcept { ctx->xmm[0].f64[0] = std::atan(arg_xmm0_f64(ctx)); }
void crt_atan2(CPUContext* ctx) noexcept { ctx->xmm[0].f64[0] = std::atan2(arg_xmm0_f64(ctx), arg_xmm1_f64(ctx)); }
void crt_sqrt(CPUContext* ctx) noexcept { ctx->xmm[0].f64[0] = std::sqrt(arg_xmm0_f64(ctx)); }
void crt_pow(CPUContext* ctx) noexcept { ctx->xmm[0].f64[0] = std::pow(arg_xmm0_f64(ctx), arg_xmm1_f64(ctx)); }
void crt_exp(CPUContext* ctx) noexcept { ctx->xmm[0].f64[0] = std::exp(arg_xmm0_f64(ctx)); }
void crt_log(CPUContext* ctx) noexcept { ctx->xmm[0].f64[0] = std::log(arg_xmm0_f64(ctx)); }
void crt_log10(CPUContext* ctx) noexcept { ctx->xmm[0].f64[0] = std::log10(arg_xmm0_f64(ctx)); }
void crt_ceil(CPUContext* ctx) noexcept { ctx->xmm[0].f64[0] = std::ceil(arg_xmm0_f64(ctx)); }
void crt_floor(CPUContext* ctx) noexcept { ctx->xmm[0].f64[0] = std::floor(arg_xmm0_f64(ctx)); }
void crt_fmod(CPUContext* ctx) noexcept { ctx->xmm[0].f64[0] = std::fmod(arg_xmm0_f64(ctx), arg_xmm1_f64(ctx)); }

void crt_sinf(CPUContext* ctx) noexcept { ctx->xmm[0].f32[0] = std::sinf(arg_xmm0_f32(ctx)); }
void crt_cosf(CPUContext* ctx) noexcept { ctx->xmm[0].f32[0] = std::cosf(arg_xmm0_f32(ctx)); }
void crt_tanf(CPUContext* ctx) noexcept { ctx->xmm[0].f32[0] = std::tanf(arg_xmm0_f32(ctx)); }
void crt_asinf(CPUContext* ctx) noexcept { ctx->xmm[0].f32[0] = std::asinf(arg_xmm0_f32(ctx)); }
void crt_acosf(CPUContext* ctx) noexcept { ctx->xmm[0].f32[0] = std::acosf(arg_xmm0_f32(ctx)); }
void crt_atanf(CPUContext* ctx) noexcept { ctx->xmm[0].f32[0] = std::atanf(arg_xmm0_f32(ctx)); }
void crt_atan2f(CPUContext* ctx) noexcept { ctx->xmm[0].f32[0] = std::atan2f(arg_xmm0_f32(ctx), arg_xmm1_f32(ctx)); }
void crt_sqrtf(CPUContext* ctx) noexcept { ctx->xmm[0].f32[0] = std::sqrtf(arg_xmm0_f32(ctx)); }
void crt_powf(CPUContext* ctx) noexcept { ctx->xmm[0].f32[0] = std::powf(arg_xmm0_f32(ctx), arg_xmm1_f32(ctx)); }
void crt_expf(CPUContext* ctx) noexcept { ctx->xmm[0].f32[0] = std::expf(arg_xmm0_f32(ctx)); }
void crt_logf(CPUContext* ctx) noexcept { ctx->xmm[0].f32[0] = std::logf(arg_xmm0_f32(ctx)); }
void crt_log10f(CPUContext* ctx) noexcept { ctx->xmm[0].f32[0] = std::log10f(arg_xmm0_f32(ctx)); }
void crt_ceilf(CPUContext* ctx) noexcept { ctx->xmm[0].f32[0] = std::ceilf(arg_xmm0_f32(ctx)); }
void crt_floorf(CPUContext* ctx) noexcept { ctx->xmm[0].f32[0] = std::floorf(arg_xmm0_f32(ctx)); }
void crt_fmodf(CPUContext* ctx) noexcept { ctx->xmm[0].f32[0] = std::fmodf(arg_xmm0_f32(ctx), arg_xmm1_f32(ctx)); }

// Misc CRT
void crt_rand(CPUContext* ctx) noexcept { ctx->rax = static_cast<uint64_t>(std::rand()); }
void crt_srand(CPUContext* ctx) noexcept { std::srand(static_cast<unsigned int>(ctx->rcx)); ctx->rax = 0; }
void crt_errno(CPUContext* ctx) noexcept {
    static thread_local int tls_errno = 0;
    ctx->rax = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&tls_errno));
}
void crt_time64(CPUContext* ctx) noexcept {
    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    if (ctx->rcx != 0) {
        mem_write<int64_t>(ctx->rcx, now);
    }
    ctx->rax = static_cast<uint64_t>(now);
}
void crt_abort(CPUContext* ctx) noexcept { trace_shim_msg("EXIT", std::string("abort ret=") + std::to_string(ctx->rsp ? mem_read<uint64_t>(ctx->rsp) : 0)); std::abort(); }
void crt_exit(CPUContext* ctx) noexcept { trace_shim_msg("EXIT", std::string("exit ret=") + std::to_string(ctx->rsp ? mem_read<uint64_t>(ctx->rsp) : 0)); std::exit(static_cast<int>(ctx->rcx)); }

namespace {
std::array<std::recursive_mutex, 64> g_crt_locks;
std::mutex g_onexit_mutex;
std::vector<uint64_t> g_onexit_funcs;
alignas(16) uint8_t g_iob_storage[3 * 48]{};
}  // namespace

void crt_amsg_exit(CPUContext* ctx) noexcept {
    trace_shim_msg("EXIT", std::string("_amsg_exit code= ret=") + std::to_string(ctx->rsp ? mem_read<uint64_t>(ctx->rsp) : 0));
#ifdef __ANDROID__
    __android_log_print(ANDROID_LOG_ERROR, "OutlastNative",
                        "MSVCR100!_amsg_exit(%d)", static_cast<int>(ctx->rcx));
#endif
    std::exit(static_cast<int>(ctx->rcx ? ctx->rcx : 255));
}

void crt_cexit(CPUContext* ctx) noexcept {
    std::vector<uint64_t> funcs;
    {
        std::lock_guard<std::mutex> lock(g_onexit_mutex);
        funcs.swap(g_onexit_funcs);
    }
    for (auto it = funcs.rbegin(); it != funcs.rend(); ++it) {
        if (*it != 0) {
            ctx->rsp -= 8;
            mem_write<uint64_t>(ctx->rsp, 0ULL);
            dispatch_indirect_call(*it, ctx);
        }
    }
    ctx->rax = 0;
}

void crt_lock(CPUContext* ctx) noexcept {
    g_crt_locks[static_cast<size_t>(ctx->rcx) & 63U].lock();
    ctx->rax = 0;
}

void crt_unlock(CPUContext* ctx) noexcept {
    g_crt_locks[static_cast<size_t>(ctx->rcx) & 63U].unlock();
    ctx->rax = 0;
}

void crt_onexit(CPUContext* ctx) noexcept {
    if (ctx->rcx != 0) {
        std::lock_guard<std::mutex> lock(g_onexit_mutex);
        g_onexit_funcs.push_back(ctx->rcx);
    }
    ctx->rax = ctx->rcx;
}

void crt_purecall(CPUContext* ctx) noexcept {
    // ARM has weaker memory ordering than x86: UE3's render-command queue can publish a
    // command before its derived vtable store is visible, so the consumer sees the abstract
    // base vtable. Wait briefly for the real vtable and run the real virtual method instead.
    {
        const uint64_t obj = ctx->rcx;
        if (obj > 0x10000 && obj < (1ull << 47) && (obj & 7) == 0) {
            const uint64_t vt0 = __atomic_load_n(reinterpret_cast<const uint64_t*>(obj), __ATOMIC_ACQUIRE);
            for (int i = 0; i < 200000; ++i) {
                const uint64_t vt = __atomic_load_n(reinterpret_cast<const uint64_t*>(obj), __ATOMIC_ACQUIRE);
                if (vt != vt0 && vt > 0x10000) {
                    const uint64_t slot = *reinterpret_cast<const uint64_t*>(vt + 8);
                    const uint64_t saved_rsp = ctx->rsp;
                    static std::atomic<uint32_t> fixed{0};
                    const uint32_t n = ++fixed;
                    if ((n & (n - 1)) == 0) {
                        char buf[120];
                        std::snprintf(buf, sizeof(buf), "purecall recovered (late vtable) obj=0x%llx n=%u",
                                      (unsigned long long)obj, n);
                        trace_shim_msg("PURECALL", buf);
                    }
                    if (slot != 0 && dispatch_indirect_call(slot, ctx)) {
                        ctx->rsp = saved_rsp;  // shim convention: caller pops the return address
                        return;
                    }
                    ctx->rsp = saved_rsp;
                    break;
                }
                if ((i & 63) == 63) __asm__ volatile("yield" ::: "memory");
            }
        }
    }
    // Pure virtual call: log each distinct caller once (+ counts at powers of two).
    const uint64_t ret = ctx->rsp ? mem_read<uint64_t>(ctx->rsp) : 0;
    static std::mutex mu;
    static uint64_t callers[32];
    static uint64_t counts[32];
    static int n = 0;
    std::lock_guard<std::mutex> lock(mu);
    int idx = -1;
    for (int i = 0; i < n; ++i) {
        if (callers[i] == ret) { idx = i; break; }
    }
    if (idx < 0 && n < 32) { idx = n++; callers[idx] = ret; }
    if (idx >= 0) {
        const uint64_t c = ++counts[idx];
        if ((c & (c - 1)) == 0) {
            char buf[160];
            std::snprintf(buf, sizeof(buf), "purecall ret=0x%llx rcx=0x%llx x%llu",
                          (unsigned long long)ret, (unsigned long long)ctx->rcx, (unsigned long long)c);
            trace_shim_msg("PURECALL", buf);
        }
    }
    ctx->rax = 0;
}

void crt_terminate(CPUContext* ctx) noexcept {
    trace_shim_msg("EXIT", std::string("terminate ret=") + std::to_string(ctx->rsp ? mem_read<uint64_t>(ctx->rsp) : 0));

#ifdef __ANDROID__
    __android_log_print(ANDROID_LOG_ERROR, "OutlastNative", "MSVCR100!terminate invoked");
#endif
    std::abort();
}

void crt_iob_func(CPUContext* ctx) noexcept {
    ctx->rax = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(g_iob_storage));
}

// MSVC CRT startup initializers (_initterm / _initterm_e / __getmainargs / _ismbblead)
void crt_initterm(CPUContext* ctx) noexcept {
    const uint64_t begin_va = ctx->rcx;
    const uint64_t end_va = ctx->rdx;
    size_t ran = 0;
    if (begin_va != 0 && end_va > begin_va && (end_va - begin_va) <= (16ULL * 1024ULL * 1024ULL)) {
        for (uint64_t cur = begin_va; cur < end_va; cur += 8) {
            const uint64_t fn_va = mem_read<uint64_t>(cur);
            if (fn_va != 0) {
                const uint64_t saved_rcx = ctx->rcx;
                const uint64_t saved_rdx = ctx->rdx;
                ctx->rsp -= 8;
                mem_write<uint64_t>(ctx->rsp, 0ULL);
                dispatch_indirect_call(fn_va, ctx);
                ctx->rcx = saved_rcx;
                ctx->rdx = saved_rdx;
                ++ran;
            }
        }
    }
#ifdef __ANDROID__
    __android_log_print(ANDROID_LOG_INFO, "OutlastNative",
                        "MSVCR100!_initterm(0x%llx..0x%llx) ran %zu static initializers",
                        static_cast<unsigned long long>(begin_va),
                        static_cast<unsigned long long>(end_va), ran);
#endif
    ctx->rax = 0;
}

void crt_initterm_e(CPUContext* ctx) noexcept {
    const uint64_t begin_va = ctx->rcx;
    const uint64_t end_va = ctx->rdx;
    size_t ran = 0;
    if (begin_va != 0 && end_va > begin_va && (end_va - begin_va) <= (16ULL * 1024ULL * 1024ULL)) {
        for (uint64_t cur = begin_va; cur < end_va; cur += 8) {
            const uint64_t fn_va = mem_read<uint64_t>(cur);
            if (fn_va != 0) {
                const uint64_t saved_rcx = ctx->rcx;
                const uint64_t saved_rdx = ctx->rdx;
                ctx->rax = 0;
                ctx->rsp -= 8;
                mem_write<uint64_t>(ctx->rsp, 0ULL);
                dispatch_indirect_call(fn_va, ctx);
                ctx->rcx = saved_rcx;
                ctx->rdx = saved_rdx;
                ++ran;
                if (static_cast<int32_t>(ctx->rax & 0xFFFFFFFFu) != 0) {
                    return;
                }
            }
        }
    }
#ifdef __ANDROID__
    __android_log_print(ANDROID_LOG_INFO, "OutlastNative",
                        "MSVCR100!_initterm_e(0x%llx..0x%llx) ran %zu initializers",
                        static_cast<unsigned long long>(begin_va),
                        static_cast<unsigned long long>(end_va), ran);
#endif
    ctx->rax = 0;
}

void crt_getmainargs(CPUContext* ctx) noexcept {
    static char arg0[] = "OLGame.exe";
    static char* argv_arr[2] = {arg0, nullptr};
    static char* env_arr[1] = {nullptr};
    if (ctx->rcx != 0) {
        mem_write<int32_t>(ctx->rcx, 1);
    }
    if (ctx->rdx != 0) {
        mem_write<uint64_t>(ctx->rdx, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(argv_arr)));
    }
    if (ctx->r8 != 0) {
        mem_write<uint64_t>(ctx->r8, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(env_arr)));
    }
    ctx->rax = 0;
}

void crt_ismbblead(CPUContext* ctx) noexcept {
    (void)ctx;
    ctx->rax = 0;
}

void crt_strncpy(CPUContext* ctx) noexcept {
    char* dst = reinterpret_cast<char*>(mem_translate(ctx->rcx));
    const char* src = reinterpret_cast<const char*>(mem_translate(ctx->rdx));
    if (dst != nullptr && src != nullptr && ctx->r8 > 0) {
        std::strncpy(dst, src, static_cast<size_t>(ctx->r8));
    }
    ctx->rax = ctx->rcx;
}

void crt_strcpy_s(CPUContext* ctx) noexcept {
    char* dst = reinterpret_cast<char*>(mem_translate(ctx->rcx));
    const size_t cap = static_cast<size_t>(ctx->rdx);
    const char* src = reinterpret_cast<const char*>(mem_translate(ctx->r8));
    if (dst != nullptr && cap > 0) {
        if (src != nullptr) {
            std::strncpy(dst, src, cap - 1);
            dst[cap - 1] = '\0';
        } else {
            dst[0] = '\0';
        }
    }
    ctx->rax = 0;
}

void crt_strcat_s(CPUContext* ctx) noexcept {
    char* dst = reinterpret_cast<char*>(mem_translate(ctx->rcx));
    const size_t cap = static_cast<size_t>(ctx->rdx);
    const char* src = reinterpret_cast<const char*>(mem_translate(ctx->r8));
    if (dst != nullptr && src != nullptr && cap > 0) {
        const size_t cur = ::strnlen(dst, cap);
        if (cur + 1 < cap) {
            std::strncat(dst, src, cap - cur - 1);
        }
    }
    ctx->rax = 0;
}

void crt_strncpy_s(CPUContext* ctx) noexcept {
    char* dst = reinterpret_cast<char*>(mem_translate(ctx->rcx));
    const size_t cap = static_cast<size_t>(ctx->rdx);
    const char* src = reinterpret_cast<const char*>(mem_translate(ctx->r8));
    const size_t count = static_cast<size_t>(ctx->r9);
    if (dst != nullptr && cap > 0) {
        const size_t n = std::min(cap - 1, count);
        if (src != nullptr) {
            std::strncpy(dst, src, n);
        }
        dst[n] = '\0';
    }
    ctx->rax = 0;
}

void crt_stricmp(CPUContext* ctx) noexcept {
    const char* a = reinterpret_cast<const char*>(mem_translate(ctx->rcx));
    const char* b = reinterpret_cast<const char*>(mem_translate(ctx->rdx));
    ctx->rax = static_cast<uint64_t>(static_cast<int64_t>(::strcasecmp(a ? a : "", b ? b : "")));
}

using outlast::win64::WCHAR;
using outlast::win64::win64_wrap;

int w16_ncmp(const WCHAR* a, const WCHAR* b, size_t n) noexcept {
    if (!a) a = u"";
    if (!b) b = u"";
    for (size_t i = 0; i < n; ++i) {
        if (a[i] != b[i] || a[i] == 0) {
            return static_cast<int>(a[i]) - static_cast<int>(b[i]);
        }
    }
    return 0;
}

const WCHAR* w16_chr(const WCHAR* s, uint32_t ch) noexcept {
    if (!s) return nullptr;
    const WCHAR target = static_cast<WCHAR>(ch);
    for (; *s != 0; ++s) {
        if (*s == target) return s;
    }
    return (target == 0) ? s : nullptr;
}

const WCHAR* w16_rchr(const WCHAR* s, uint32_t ch) noexcept {
    if (!s) return nullptr;
    const WCHAR target = static_cast<WCHAR>(ch);
    const WCHAR* last = nullptr;
    for (; *s != 0; ++s) {
        if (*s == target) last = s;
    }
    return (target == 0) ? s : last;
}

const WCHAR* w16_str(const WCHAR* a, const WCHAR* b) noexcept {
    if (!a || !b) return nullptr;
    if (*b == 0) return a;
    for (; *a != 0; ++a) {
        const WCHAR* pa = a;
        const WCHAR* pb = b;
        while (*pa != 0 && *pb != 0 && *pa == *pb) {
            ++pa;
            ++pb;
        }
        if (*pb == 0) return a;
    }
    return nullptr;
}

size_t w16_nlen(const WCHAR* s, size_t max_len) noexcept {
    size_t len = 0;
    while (s != nullptr && len < max_len && s[len] != 0) {
        ++len;
    }
    return len;
}

int w16_cpy_s(WCHAR* dst, size_t cap, const WCHAR* src) noexcept {
    if (dst != nullptr && cap > 0) {
        size_t i = 0;
        if (src != nullptr) {
            while (i + 1 < cap && src[i] != 0) {
                dst[i] = src[i];
                ++i;
            }
        }
        dst[i] = 0;
    }
    return 0;
}

int w16_cat_s(WCHAR* dst, size_t cap, const WCHAR* src) noexcept {
    if (dst != nullptr && src != nullptr && cap > 0) {
        size_t cur = w16_nlen(dst, cap);
        while (cur + 1 < cap && *src != 0) {
            dst[cur++] = *src++;
        }
        if (cur < cap) dst[cur] = 0;
    }
    return 0;
}

int w16_ncpy_s(WCHAR* dst, size_t cap, const WCHAR* src, size_t count) noexcept {
    if (dst != nullptr && cap > 0) {
        const size_t limit = std::min(cap - 1, count);
        size_t i = 0;
        if (src != nullptr) {
            while (i < limit && src[i] != 0) {
                dst[i] = src[i];
                ++i;
            }
        }
        dst[i] = 0;
    }
    return 0;
}

int w16_ncat_s(WCHAR* dst, size_t cap, const WCHAR* src, size_t count) noexcept {
    if (dst != nullptr && src != nullptr && cap > 0) {
        size_t cur = w16_nlen(dst, cap);
        size_t copied = 0;
        while (cur + 1 < cap && copied < count && src[copied] != 0) {
            dst[cur++] = src[copied++];
        }
        if (cur < cap) dst[cur] = 0;
    }
    return 0;
}

int w16_icmp(const WCHAR* a, const WCHAR* b) noexcept {
    if (!a) a = u"";
    if (!b) b = u"";
    for (size_t i = 0;; ++i) {
        const WCHAR ca = (a[i] >= u'A' && a[i] <= u'Z') ? static_cast<WCHAR>(a[i] + 32) : a[i];
        const WCHAR cb = (b[i] >= u'A' && b[i] <= u'Z') ? static_cast<WCHAR>(b[i] + 32) : b[i];
        if (ca != cb || ca == 0) {
            return static_cast<int>(ca) - static_cast<int>(cb);
        }
    }
}

int w16_nicmp(const WCHAR* a, const WCHAR* b, size_t n) noexcept {
    if (!a) a = u"";
    if (!b) b = u"";
    for (size_t i = 0; i < n; ++i) {
        const WCHAR ca = (a[i] >= u'A' && a[i] <= u'Z') ? static_cast<WCHAR>(a[i] + 32) : a[i];
        const WCHAR cb = (b[i] >= u'A' && b[i] <= u'Z') ? static_cast<WCHAR>(b[i] + 32) : b[i];
        if (ca != cb || ca == 0) {
            return static_cast<int>(ca) - static_cast<int>(cb);
        }
    }
    return 0;
}

std::string format_win64_va(const char* fmt, bool wide_fmt, uint64_t va_addr,
                           std::initializer_list<uint64_t> inline_args = {}) {
    if (fmt == nullptr) {
        return "";
    }
    std::string out;
    size_t arg_idx = 0;
    auto next_arg = [&]() -> uint64_t {
        const size_t idx = arg_idx++;
        if (idx < inline_args.size()) {
            return inline_args.begin()[idx];
        }
        if (va_addr == 0) {
            return 0;
        }
        return mem_read<uint64_t>(va_addr + (idx - inline_args.size()) * 8ULL);
    };

    for (const char* p = fmt; *p != '\0'; ++p) {
        if (*p != '%') {
            out.push_back(*p);
            continue;
        }
        const char* spec_start = p;
        ++p;
        if (*p == '%') {
            out.push_back('%');
            continue;
        }
        std::string flags;
        while (*p == '-' || *p == '+' || *p == ' ' || *p == '#' || *p == '0') {
            flags.push_back(*p++);
        }
        int width = 0;
        if (*p == '*') {
            width = static_cast<int32_t>(next_arg());
            if (width < 0) {
                flags.push_back('-');
                width = -width;
            }
            ++p;
        } else {
            while (*p >= '0' && *p <= '9') width = width * 10 + (*p++ - '0');
        }
        width = std::min(width, 4096);
        int prec = -1;
        if (*p == '.') {
            ++p;
            prec = 0;
            if (*p == '*') {
                prec = static_cast<int32_t>(next_arg());
                ++p;
            } else {
                while (*p >= '0' && *p <= '9') prec = prec * 10 + (*p++ - '0');
            }
        }
        bool is_long_long = false;
        bool is_wide_mod = false;
        bool is_short_mod = false;
        if (p[0] == 'I' && p[1] == '6' && p[2] == '4') {
            is_long_long = true;
            p += 3;
        } else if (p[0] == 'l' && p[1] == 'l') {
            is_long_long = true;
            p += 2;
        } else if (*p == 'l') {
            is_wide_mod = true;
            ++p;
        } else if (*p == 'h') {
            is_short_mod = true;
            ++p;
        } else if (*p == 'z' || *p == 'I') {
            is_long_long = true;
            ++p;
        }
        const char conv = *p;
        if (conv == '\0') {
            out.append(spec_start);
            break;
        }
        if (va_addr == 0 && arg_idx >= inline_args.size()) {
            out.append(spec_start, static_cast<size_t>(p - spec_start + 1));
            continue;
        }
        const uint64_t raw = next_arg();
        // Text conversions: precision limits characters read, width pads.
        const auto pad_append = [&](const std::string& text, size_t chars) {
            const size_t pad = static_cast<size_t>(width) > chars ? static_cast<size_t>(width) - chars : 0;
            const bool left = flags.find('-') != std::string::npos;
            if (!left) out.append(pad, ' ');
            out.append(text);
            if (left) out.append(pad, ' ');
        };
        // Numeric conversions: rebuild the spec for the host snprintf.
        const auto num_append = [&](const char* len_mod, auto value) {
            std::string spec = "%" + flags + "*.*" + len_mod;
            spec.push_back(conv);
            const int n = std::snprintf(nullptr, 0, spec.c_str(), width, prec, value);
            if (n <= 0) return;
            const size_t at = out.size();
            out.resize(at + static_cast<size_t>(n) + 1);
            std::snprintf(&out[at], static_cast<size_t>(n) + 1, spec.c_str(), width, prec, value);
            out.resize(at + static_cast<size_t>(n));
        };
        const size_t max_chars = prec >= 0 ? static_cast<size_t>(prec) : SIZE_MAX;
        if (conv == 's' || conv == 'S') {
            const bool is_wide_str = (conv == 's') ? (wide_fmt ? !is_short_mod : is_wide_mod)
                                                   : (wide_fmt ? is_short_mod : !is_wide_mod);
            std::string text;
            size_t chars = 0;
            if (raw == 0) {
                text = "(null)";
                chars = text.size();
            } else if (is_wide_str) {
                const WCHAR* ws = reinterpret_cast<const WCHAR*>(mem_translate(raw));
                while (chars < max_chars && ws[chars] != 0) ++chars;
                const std::u16string part(reinterpret_cast<const char16_t*>(ws), chars);
                text = outlast::win64::utf16_to_utf8(reinterpret_cast<const WCHAR*>(part.c_str()));
            } else {
                const char* ns = reinterpret_cast<const char*>(mem_translate(raw));
                while (chars < max_chars && ns[chars] != 0) ++chars;
                text.assign(ns, chars);
            }
            pad_append(text, chars);
        } else if (conv == 'c' || conv == 'C') {
            const WCHAR one[2] = {static_cast<WCHAR>(raw & 0xFFFFU), 0};
            if (one[0] != 0) {
                pad_append(outlast::win64::utf16_to_utf8(one), 1);
            }
        } else if (conv == 'd' || conv == 'i') {
            if (is_long_long) {
                num_append("ll", static_cast<long long>(static_cast<int64_t>(raw)));
            } else {
                num_append("", static_cast<int>(static_cast<int32_t>(raw)));
            }
        } else if (conv == 'u' || conv == 'x' || conv == 'X' || conv == 'o') {
            if (is_long_long) {
                num_append("ll", static_cast<unsigned long long>(raw));
            } else {
                num_append("", static_cast<unsigned int>(raw));
            }
        } else if (conv == 'p') {
            char tmp[32];
            std::snprintf(tmp, sizeof(tmp), "0x%llx", static_cast<unsigned long long>(raw));
            out.append(tmp);
        } else if (conv == 'f' || conv == 'F' || conv == 'g' || conv == 'G' || conv == 'e' || conv == 'E') {
            double d = 0.0;
            std::memcpy(&d, &raw, sizeof(d));
            num_append("", d);
        } else {
            out.append(spec_start, static_cast<size_t>(p - spec_start + 1));
        }
    }
    return out;
}

// MSVC return values matter: UE3's FString::Printf only grows its buffer when the call
// returns -1. Returning the truncated length silently cut every long string.
template <typename Ch>
void put_formatted(CPUContext* ctx, Ch* dst, size_t cap, size_t count,
                   const Ch* text, size_t len, bool secure) noexcept {
    const uint64_t fail = static_cast<uint64_t>(-1);
    if (dst == nullptr) {
        ctx->rax = static_cast<uint64_t>(len);  // length query
        return;
    }
    if (secure) {
        // *_s: always terminated; -1 if anything was cut.
        if (cap == 0) {
            ctx->rax = fail;
            return;
        }
        const size_t n = std::min({len, count, cap - 1});
        std::memcpy(dst, text, n * sizeof(Ch));
        dst[n] = 0;
        ctx->rax = n == len ? static_cast<uint64_t>(len) : fail;
        return;
    }
    // _vsnprintf family: exactly fitting text is not terminated; -1 if it does not fit.
    std::memcpy(dst, text, std::min(len, count) * sizeof(Ch));
    if (len < count) dst[len] = 0;
    ctx->rax = len <= count ? static_cast<uint64_t>(len) : fail;
}

void write_narrow_buf(CPUContext* ctx, char* dst, size_t cap, size_t count,
                      const std::string& formatted, bool secure) noexcept {
    put_formatted<char>(ctx, dst, cap, count, formatted.data(), formatted.size(), secure);
}

void write_wide_buf(CPUContext* ctx, WCHAR* dst, size_t cap, size_t count,
                    const std::string& formatted, bool secure) noexcept {
    const size_t len = outlast::win64::utf8_to_utf16(formatted, nullptr, 0);
    std::vector<WCHAR> wide(len + 1);
    outlast::win64::utf8_to_utf16(formatted, wide.data(), len + 1);
    put_formatted<WCHAR>(ctx, dst, cap, count, wide.data(), len, secure);
}

// The game formats thousands of strings; writing each one to logcat and the trace file
// costs frame time. Keep problem messages, and everything when diag.txt exists.
void trace_printf(const char* tag, const std::string& msg) noexcept {
    static const bool all = access("/sdcard/Outlast/diag.txt", F_OK) == 0;
    if (all || msg.find("rror") != std::string::npos || msg.find("arning") != std::string::npos ||
        msg.find("ail") != std::string::npos || msg.find("Missing") != std::string::npos) {
        trace_shim_msg(tag, msg);
    }
}

void crt_vsnprintf_s(CPUContext* ctx) noexcept {
    char* dst = reinterpret_cast<char*>(mem_translate(ctx->rcx));
    const size_t cap = static_cast<size_t>(ctx->rdx);
    const size_t count = static_cast<size_t>(ctx->r8);
    const char* fmt = reinterpret_cast<const char*>(mem_translate(ctx->r9));
    const uint64_t va_addr = (ctx->rsp != 0) ? mem_read<uint64_t>(ctx->rsp + 0x28) : 0ULL;
    const std::string formatted = format_win64_va(fmt, false, va_addr);
    trace_printf("_vsnprintf_s", formatted);
    write_narrow_buf(ctx, dst, cap, count, formatted, true);
}

void crt_vsnwprintf_s(CPUContext* ctx) noexcept {
    WCHAR* dst = reinterpret_cast<WCHAR*>(mem_translate(ctx->rcx));
    const size_t cap = static_cast<size_t>(ctx->rdx);
    const size_t count = static_cast<size_t>(ctx->r8);
    const WCHAR* fmt_w = reinterpret_cast<const WCHAR*>(mem_translate(ctx->r9));
    const uint64_t va_addr = (ctx->rsp != 0) ? mem_read<uint64_t>(ctx->rsp + 0x28) : 0ULL;
    const std::string fmt_u8 = outlast::win64::utf16_to_utf8(fmt_w);
    const std::string formatted = format_win64_va(fmt_u8.c_str(), true, va_addr);
    trace_printf("_vsnwprintf_s", formatted);
    write_wide_buf(ctx, dst, cap, count, formatted, true);
}

void crt_vsnprintf(CPUContext* ctx) noexcept {
    char* dst = reinterpret_cast<char*>(mem_translate(ctx->rcx));
    const size_t count = static_cast<size_t>(ctx->rdx);
    const char* fmt = reinterpret_cast<const char*>(mem_translate(ctx->r8));
    const std::string formatted = format_win64_va(fmt, false, ctx->r9);
    trace_printf("_vsnprintf", formatted);
    write_narrow_buf(ctx, dst, count, count, formatted, false);
}

void crt_vsnwprintf(CPUContext* ctx) noexcept {
    WCHAR* dst = reinterpret_cast<WCHAR*>(mem_translate(ctx->rcx));
    const size_t count = static_cast<size_t>(ctx->rdx);
    const WCHAR* fmt_w = reinterpret_cast<const WCHAR*>(mem_translate(ctx->r8));
    const std::string fmt_u8 = outlast::win64::utf16_to_utf8(fmt_w);
    const std::string formatted = format_win64_va(fmt_u8.c_str(), true, ctx->r9);
    trace_printf("_vsnwprintf", formatted);
    write_wide_buf(ctx, dst, count, count, formatted, false);
}

void crt_swprintf_s(CPUContext* ctx) noexcept {
    WCHAR* dst = reinterpret_cast<WCHAR*>(mem_translate(ctx->rcx));
    const size_t cap = static_cast<size_t>(ctx->rdx);
    const WCHAR* fmt_w = reinterpret_cast<const WCHAR*>(mem_translate(ctx->r8));
    const uint64_t stack_va = (ctx->rsp != 0) ? (ctx->rsp + 0x28) : 0ULL;
    const std::string fmt_u8 = outlast::win64::utf16_to_utf8(fmt_w);
    const std::string formatted = format_win64_va(fmt_u8.c_str(), true, stack_va, {ctx->r9});
    trace_printf("swprintf_s", formatted);
    write_wide_buf(ctx, dst, cap, cap, formatted, true);
}

void crt_snwprintf_s(CPUContext* ctx) noexcept {
    WCHAR* dst = reinterpret_cast<WCHAR*>(mem_translate(ctx->rcx));
    const size_t cap = static_cast<size_t>(ctx->rdx);
    const size_t count = static_cast<size_t>(ctx->r8);
    const WCHAR* fmt_w = reinterpret_cast<const WCHAR*>(mem_translate(ctx->r9));
    const uint64_t stack_va = (ctx->rsp != 0) ? (ctx->rsp + 0x28) : 0ULL;
    const std::string fmt_u8 = outlast::win64::utf16_to_utf8(fmt_w);
    const std::string formatted = format_win64_va(fmt_u8.c_str(), true, stack_va);
    trace_printf("_snwprintf_s", formatted);
    write_wide_buf(ctx, dst, cap, count, formatted, true);
}

void crt_vscwprintf(CPUContext* ctx) noexcept {
    const WCHAR* fmt_w = reinterpret_cast<const WCHAR*>(mem_translate(ctx->rcx));
    const std::string fmt_u8 = outlast::win64::utf16_to_utf8(fmt_w);
    const std::string formatted = format_win64_va(fmt_u8.c_str(), true, ctx->rdx);
    write_wide_buf(ctx, nullptr, 0, 0, formatted, false);
}namespace win64_vararg_detail {

struct Win64VarArgCursor {
    const outlast::CPUContext* ctx;
    size_t arg_index; // 0=rcx, 1=rdx, 2=r8, 3=r9, 4=[rsp+0x28], ...

    uint64_t next_u64() {
        const size_t idx = arg_index++;
        switch (idx) {
            case 0: return ctx->rcx;
            case 1: return ctx->rdx;
            case 2: return ctx->r8;
            case 3: return ctx->r9;
            default: {
                const uint64_t slot_va = ctx->rsp + 0x28ULL + (idx - 4ULL) * 8ULL;
                return outlast::mem_read<uint64_t>(slot_va);
            }
        }
    }
};

static std::string read_guest_cstr(uint64_t ptr, size_t max_len = 2048) {
    if (ptr < 0x10000ULL) return "(null)";
    std::string out;
    for (size_t i = 0; i < max_len; ++i) {
        const char ch = outlast::mem_read<char>(ptr + i);
        if (ch == '\0') break;
        out.push_back(ch);
    }
    return out;
}

static std::string read_guest_wstr_utf8(uint64_t ptr, size_t max_len = 2048) {
    if (ptr < 0x10000ULL) return "(null)";
    std::string out;
    for (size_t i = 0; i < max_len; ++i) {
        const uint16_t ch = outlast::mem_read<uint16_t>(ptr + i * sizeof(uint16_t));
        if (ch == 0) break;
        if (ch < 0x80) {
            out.push_back(static_cast<char>(ch));
        } else if (ch < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (ch >> 6)));
            out.push_back(static_cast<char>(0x80 | (ch & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xE0 | (ch >> 12)));
            out.push_back(static_cast<char>(0x80 | ((ch >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (ch & 0x3F)));
        }
    }
    return out;
}

[[maybe_unused]] static std::string format_win64_printf(const std::string& fmt, Win64VarArgCursor& args, bool wide_default_s) {
    std::string out;
    out.reserve(fmt.size() + 64);
    size_t i = 0;
    while (i < fmt.size()) {
        if (fmt[i] != '%') {
            out.push_back(fmt[i++]);
            continue;
        }
        if (i + 1 < fmt.size() && fmt[i + 1] == '%') {
            out.push_back('%');
            i += 2;
            continue;
        }
        size_t start = i++;
        std::string spec = "%";
        while (i < fmt.size() && std::strchr("-+ #0", fmt[i])) {
            spec.push_back(fmt[i++]);
        }
        if (i < fmt.size() && fmt[i] == '*') {
            int w = static_cast<int>(args.next_u64() & 0xFFFFFFFFULL);
            spec += std::to_string(w);
            i++;
        } else {
            while (i < fmt.size() && std::isdigit(static_cast<unsigned char>(fmt[i]))) {
                spec.push_back(fmt[i++]);
            }
        }
        if (i < fmt.size() && fmt[i] == '.') {
            spec.push_back(fmt[i++]);
            if (i < fmt.size() && fmt[i] == '*') {
                int p = static_cast<int>(args.next_u64() & 0xFFFFFFFFULL);
                spec += std::to_string(p);
                i++;
            } else {
                while (i < fmt.size() && std::isdigit(static_cast<unsigned char>(fmt[i]))) {
                    spec.push_back(fmt[i++]);
                }
            }
        }
        bool is_long = false;
        bool is_long_long = false;
        if (i < fmt.size() && fmt[i] == 'l') {
            is_long = true;
            i++;
            if (i < fmt.size() && fmt[i] == 'l') {
                is_long_long = true;
                i++;
            }
        } else if (i + 2 < fmt.size() && fmt.compare(i, 3, "I64") == 0) {
            is_long_long = true;
            i += 3;
        } else if (i < fmt.size() && (fmt[i] == 'h' || fmt[i] == 'z' || fmt[i] == 't')) {
            if (fmt[i] == 'z' || fmt[i] == 't') is_long_long = true;
            i++;
            if (i < fmt.size() && fmt[i] == 'h') i++;
        }

        if (i >= fmt.size()) {
            out.append(fmt.substr(start));
            break;
        }

        char conv = fmt[i++];
        char tmp[512];
        switch (conv) {
            case 's':
            case 'S': {
                uint64_t ptr = args.next_u64();
                bool use_wide = (conv == 'S') ? !wide_default_s : (wide_default_s || is_long);
                std::string s = use_wide ? read_guest_wstr_utf8(ptr) : read_guest_cstr(ptr);
                out.append(s);
                break;
            }
            case 'c':
            case 'C': {
                uint32_t ch = static_cast<uint32_t>(args.next_u64() & 0xFFFFU);
                if (ch < 0x80) out.push_back(static_cast<char>(ch));
                else out.push_back('?');
                break;
            }
            case 'd':
            case 'i': {
                uint64_t raw = args.next_u64();
                if (is_long_long) {
                    std::string f = spec + "lld";
                    std::snprintf(tmp, sizeof(tmp), f.c_str(), static_cast<long long>(raw));
                } else {
                    std::string f = spec + "d";
                    std::snprintf(tmp, sizeof(tmp), f.c_str(), static_cast<int>(raw));
                }
                out.append(tmp);
                break;
            }
            case 'u':
            case 'x':
            case 'X':
            case 'o': {
                uint64_t raw = args.next_u64();
                if (is_long_long) {
                    std::string f = spec + "ll" + conv;
                    std::snprintf(tmp, sizeof(tmp), f.c_str(), static_cast<unsigned long long>(raw));
                } else {
                    std::string f = spec + conv;
                    std::snprintf(tmp, sizeof(tmp), f.c_str(), static_cast<unsigned int>(raw));
                }
                out.append(tmp);
                break;
            }
            case 'p': {
                uint64_t raw = args.next_u64();
                std::snprintf(tmp, sizeof(tmp), "0x%llx", static_cast<unsigned long long>(raw));
                out.append(tmp);
                break;
            }
            case 'f':
            case 'F':
            case 'e':
            case 'E':
            case 'g':
            case 'G': {
                uint64_t raw = args.next_u64();
                double d = 0.0;
                std::memcpy(&d, &raw, sizeof(double));
                std::string f = spec + conv;
                std::snprintf(tmp, sizeof(tmp), f.c_str(), d);
                out.append(tmp);
                break;
            }
            default: {
                out.append(fmt.substr(start, i - start));
                break;
            }
        }
    }
    return out;
}

} // namespace win64_vararg_detail



void crt_scwprintf(CPUContext* ctx) noexcept {
    const WCHAR* fmt_w = reinterpret_cast<const WCHAR*>(mem_translate(ctx->rcx));
    const std::string fmt_u8 = outlast::win64::utf16_to_utf8(fmt_w);
    const uint64_t stack_va = (ctx->rsp != 0) ? (ctx->rsp + 0x28) : 0ULL;
    // Note: Win64 varargs start in rdx, r8, r9, then stack; pass rdx as inline_arg0 for 1st arg.
    const std::string formatted = format_win64_va(fmt_u8.c_str(), true, stack_va, {ctx->rdx, ctx->r8, ctx->r9});
    write_wide_buf(ctx, nullptr, 0, 0, formatted, false);
}

void crt_snprintf(CPUContext* ctx) noexcept {
    char* dst = reinterpret_cast<char*>(mem_translate(ctx->rcx));
    const size_t cap = static_cast<size_t>(ctx->rdx);
    const char* fmt = reinterpret_cast<const char*>(mem_translate(ctx->r8));
    const uint64_t stack_va = (ctx->rsp != 0) ? (ctx->rsp + 0x28) : 0ULL;
    const std::string formatted = format_win64_va(fmt, false, stack_va, {ctx->r9});
    write_narrow_buf(ctx, dst, cap, cap, formatted, false);
}

void crt_sprintf_s(CPUContext* ctx) noexcept {
    char* dst = reinterpret_cast<char*>(mem_translate(ctx->rcx));
    const size_t cap = static_cast<size_t>(ctx->rdx);
    const char* fmt = reinterpret_cast<const char*>(mem_translate(ctx->r8));
    const uint64_t stack_va = (ctx->rsp != 0) ? (ctx->rsp + 0x28) : 0ULL;
    const std::string formatted = format_win64_va(fmt, false, stack_va, {ctx->r9});
    write_narrow_buf(ctx, dst, cap, cap, formatted, true);
}

void crt_sprintf(CPUContext* ctx) noexcept {
    char* dst = reinterpret_cast<char*>(mem_translate(ctx->rcx));
    const char* fmt = reinterpret_cast<const char*>(mem_translate(ctx->rdx));
    const uint64_t stack_va = (ctx->rsp != 0) ? (ctx->rsp + 0x28) : 0ULL;
    const std::string formatted = format_win64_va(fmt, false, stack_va, {ctx->r8, ctx->r9});
    write_narrow_buf(ctx, dst, 4096, 4096, formatted, false);
}

void register_msvcr100_shims() {
    register_shim("MSVCR100.DLL", "malloc", &crt_malloc);
    register_shim("MSVCR100.DLL", "realloc", &crt_realloc);
    register_shim("MSVCR100.DLL", "free", &crt_free);
    register_shim("MSVCR100.DLL", "_aligned_malloc", &crt_aligned_malloc);
    register_shim("MSVCR100.DLL", "_aligned_free", &crt_aligned_free);
    register_shim("MSVCR100.DLL", "memcpy", &crt_memcpy);
    register_shim("MSVCR100.DLL", "memmove", &crt_memmove);
    register_shim("MSVCR100.DLL", "memset", &crt_memset);
    register_shim("MSVCR100.DLL", "memcmp", &crt_memcmp);
    register_shim("MSVCR100.DLL", "atoi", &crt_atoi);
    register_shim("MSVCR100.DLL", "atof", &crt_atof);
    register_shim("MSVCR100.DLL", "strncmp", &crt_strncmp);
    register_shim("MSVCR100.DLL", "strchr", &crt_strchr);
    register_shim("MSVCR100.DLL", "strrchr", &crt_strrchr);
    register_shim("MSVCR100.DLL", "strstr", &crt_strstr);
    register_shim("MSVCR100.DLL", "_strdup", &crt_strdup);
    register_shim("MSVCR100.DLL", "tolower", &crt_tolower);
    register_shim("MSVCR100.DLL", "isdigit", &crt_isdigit);
    register_shim("MSVCR100.DLL", "isspace", &crt_isspace);
    register_shim("MSVCR100.DLL", "isxdigit", &crt_isxdigit);
    register_shim("MSVCR100.DLL", "sin", &crt_sin);
    register_shim("MSVCR100.DLL", "cos", &crt_cos);
    register_shim("MSVCR100.DLL", "tan", &crt_tan);
    register_shim("MSVCR100.DLL", "asin", &crt_asin);
    register_shim("MSVCR100.DLL", "acos", &crt_acos);
    register_shim("MSVCR100.DLL", "atan", &crt_atan);
    register_shim("MSVCR100.DLL", "atan2", &crt_atan2);
    register_shim("MSVCR100.DLL", "sqrt", &crt_sqrt);
    register_shim("MSVCR100.DLL", "pow", &crt_pow);
    register_shim("MSVCR100.DLL", "exp", &crt_exp);
    register_shim("MSVCR100.DLL", "log", &crt_log);
    register_shim("MSVCR100.DLL", "log10", &crt_log10);
    register_shim("MSVCR100.DLL", "ceil", &crt_ceil);
    register_shim("MSVCR100.DLL", "floor", &crt_floor);
    register_shim("MSVCR100.DLL", "fmod", &crt_fmod);
    register_shim("MSVCR100.DLL", "sinf", &crt_sinf);
    register_shim("MSVCR100.DLL", "cosf", &crt_cosf);
    register_shim("MSVCR100.DLL", "tanf", &crt_tanf);
    register_shim("MSVCR100.DLL", "asinf", &crt_asinf);
    register_shim("MSVCR100.DLL", "acosf", &crt_acosf);
    register_shim("MSVCR100.DLL", "atanf", &crt_atanf);
    register_shim("MSVCR100.DLL", "atan2f", &crt_atan2f);
    register_shim("MSVCR100.DLL", "sqrtf", &crt_sqrtf);
    register_shim("MSVCR100.DLL", "powf", &crt_powf);
    register_shim("MSVCR100.DLL", "expf", &crt_expf);
    register_shim("MSVCR100.DLL", "logf", &crt_logf);
    register_shim("MSVCR100.DLL", "log10f", &crt_log10f);
    register_shim("MSVCR100.DLL", "ceilf", &crt_ceilf);
    register_shim("MSVCR100.DLL", "floorf", &crt_floorf);
    register_shim("MSVCR100.DLL", "fmodf", &crt_fmodf);
    register_shim("MSVCR100.DLL", "rand", &crt_rand);
    register_shim("MSVCR100.DLL", "srand", &crt_srand);
    register_shim("MSVCR100.DLL", "_errno", &crt_errno);
    register_shim("MSVCR100.DLL", "_time64", &crt_time64);
    register_shim("MSVCR100.DLL", "abort", &crt_abort);
    register_shim("MSVCR100.DLL", "exit", &crt_exit);
    register_shim("MSVCR100.DLL", "_exit", &crt_exit);
    register_shim("MSVCR100.DLL", "_amsg_exit", &crt_amsg_exit);
    register_shim("MSVCR100.DLL", "_cexit", &crt_cexit);
    register_shim("MSVCR100.DLL", "_c_exit", &crt_cexit);
    register_shim("MSVCR100.DLL", "_lock", &crt_lock);
    register_shim("MSVCR100.DLL", "_unlock", &crt_unlock);
    register_shim("MSVCR100.DLL", "_onexit", &crt_onexit);
    register_shim("MSVCR100.DLL", "__dllonexit", &crt_onexit);
    register_shim("MSVCR100.DLL", "_purecall", &crt_purecall);
    register_shim("MSVCR100.DLL", "?terminate@@YAXXZ", &crt_terminate);
    register_shim("MSVCR100.DLL", "unexpected", &crt_terminate);
    register_shim("MSVCR100.DLL", "__iob_func", &crt_iob_func);
    register_shim("MSVCR100.DLL", "_initterm", &crt_initterm);
    register_shim("MSVCR100.DLL", "_initterm_e", &crt_initterm_e);
    register_shim("MSVCR100.DLL", "__getmainargs", &crt_getmainargs);
    register_shim("MSVCR100.DLL", "_ismbblead", &crt_ismbblead);
    register_shim("MSVCR100.DLL", "strncpy", &crt_strncpy);
    register_shim("MSVCR100.DLL", "strcpy_s", &crt_strcpy_s);
    register_shim("MSVCR100.DLL", "strcat_s", &crt_strcat_s);
    register_shim("MSVCR100.DLL", "strncpy_s", &crt_strncpy_s);
    register_shim("MSVCR100.DLL", "_stricmp", &crt_stricmp);
    register_shim("MSVCR100.DLL", "wcsncmp", &win64_wrap<w16_ncmp>);
    register_shim("MSVCR100.DLL", "wcschr", &win64_wrap<w16_chr>);
    register_shim("MSVCR100.DLL", "wcsrchr", &win64_wrap<w16_rchr>);
    register_shim("MSVCR100.DLL", "wcsstr", &win64_wrap<w16_str>);
    register_shim("MSVCR100.DLL", "wcsnlen", &win64_wrap<w16_nlen>);
    register_shim("MSVCR100.DLL", "wcscpy_s", &win64_wrap<w16_cpy_s>);
    register_shim("MSVCR100.DLL", "wcscat_s", &win64_wrap<w16_cat_s>);
    register_shim("MSVCR100.DLL", "wcsncpy_s", &win64_wrap<w16_ncpy_s>);
    register_shim("MSVCR100.DLL", "wcsncat_s", &win64_wrap<w16_ncat_s>);
    register_shim("MSVCR100.DLL", "_wcsicmp", &win64_wrap<w16_icmp>);
    register_shim("MSVCR100.DLL", "_wcsnicmp", &win64_wrap<w16_nicmp>);
    register_shim("MSVCR100.DLL", "_snprintf", &crt_snprintf);
    register_shim("MSVCR100.DLL", "sprintf", &crt_sprintf);
    register_shim("MSVCR100.DLL", "sprintf_s", &crt_sprintf_s);
    register_shim("MSVCR100.DLL", "swprintf_s", &crt_swprintf_s);
    register_shim("MSVCR100.DLL", "_snwprintf_s", &crt_snwprintf_s);
    register_shim("MSVCR100.DLL", "vswprintf_s", &crt_vsnwprintf);
    register_shim("MSVCR100.DLL", "vswprintf", &crt_vsnwprintf);
    register_shim("MSVCR100.DLL", "_vsnprintf", &crt_vsnprintf);
    register_shim("MSVCR100.DLL", "_vsnwprintf", &crt_vsnwprintf);
    register_shim("MSVCR100.DLL", "_vsnprintf_s", &crt_vsnprintf_s);
    register_shim("MSVCR100.DLL", "_vsnwprintf_s", &crt_vsnwprintf_s);
    register_shim("MSVCR100.DLL", "_scwprintf", &crt_scwprintf);
    register_shim("MSVCR100.DLL", "_vscwprintf", &crt_vscwprintf);

    // Remaining MSVCR100 & MSVCP100 symbols registered as clean stubs
    static const char* const kStubZeroSyms[] = {
        "??0exception@std@@QEAA@AEBQEBD@Z", "?what@exception@std@@UEBAPEBDXZ",
        "??1exception@std@@UEAA@XZ", "??0exception@std@@QEAA@AEBV01@@Z",
        "_beginthreadex", "_endthreadex", "_itoa_s",
        "localeconv", "_wcsicoll", "wcscoll", "rewind", "fwrite", "fseek",
        "_wstat64", "_ftime64",
        "strtok_s", "getenv_s", "sscanf_s", "sscanf", "getenv",
        "_fpclass", "fread", "ftell", "_fseeki64",
        "_wfopen_s", "fclose", "_set_abort_behavior",
        "__C_specific_handler", "wprintf",
        "swscanf_s",
        "_wstrtime_s", "_wstrdate_s",
        "_wstat64i32", "_gmtime64_s",
        "_wutime64", "__CxxFrameHandler3",
        "iswpunct",
        "_set_invalid_parameter_handler", "fgets", "fflush",
        "_set_purecall_handler", "printf", "_XcptFilter",
        "_configthreadlocale", "__setusermatherr", "_commode", "_fmode",
        "__set_app_type", "__crt_debugger_hook",
        "?_type_info_dtor_internal_method@type_info@@QEAAXXZ",
        "longjmp", "_setjmp", "_wmkdir",
        "swscanf", "fprintf"
    };
    // Each stub counts its calls and logs "[STUB HIT] name xN" on calls 1, 2, 4, 8, ... so a run shows
    // which of these "return 0" CRT functions the game really uses (those are the ones to implement).
    g_stub_names = kStubZeroSyms;
    constexpr size_t kNumStubs = sizeof(kStubZeroSyms) / sizeof(kStubZeroSyms[0]);
    [&]<size_t... I>(std::index_sequence<I...>) {
        (register_shim("MSVCR100.DLL", kStubZeroSyms[I], &stub_zero_named<I>), ...);
    }(std::make_index_sequence<kNumStubs>{});
    register_shim("MSVCR100.DLL", "_CxxThrowException", &CxxThrowException);
    register_shim("MSVCR100.DLL", "_wtoi", &crt_wtoi);
    register_shim("MSVCR100.DLL", "_wtoi64", &crt_wtoi64);
    register_shim("MSVCR100.DLL", "_wtof", &crt_wtof);
    register_shim("MSVCR100.DLL", "wcstod", &crt_wcstod);
    register_shim("MSVCR100.DLL", "wcstoul", &crt_wcstoul);
    register_shim("MSVCR100.DLL", "_wcstoui64", &crt_wcstoui64);
    register_shim("MSVCR100.DLL", "strtol", &crt_strtol);
    register_shim("MSVCR100.DLL", "strtoul", &crt_strtoul);
    register_shim("MSVCR100.DLL", "_strtoui64", &crt_strtoui64);
    register_shim("MSVCR100.DLL", "strtod", &crt_strtod);
    register_shim("MSVCR100.DLL", "strspn", &crt_strspn);
    register_shim("MSVCR100.DLL", "strcspn", &crt_strcspn);
    register_shim("MSVCR100.DLL", "modf", &crt_modf);
    register_shim("MSVCR100.DLL", "frexp", &crt_frexp);
    register_shim("MSVCR100.DLL", "ldexp", &crt_ldexp);
    register_shim("MSVCR100.DLL", "_isnan", &crt_isnan);
    register_shim("MSVCR100.DLL", "_finite", &crt_finite);
    register_shim("MSVCR100.DLL", "qsort", &crt_qsort);

    register_shim("MSVCP100.DLL", "?_Xout_of_range@std@@YAXPEBD@Z", &stub_zero);
    register_shim("MSVCP100.DLL", "?_Orphan_all@_Container_base0@std@@QEAAXXZ", &stub_zero);
    register_shim("MSVCP100.DLL", "?_Xlength_error@std@@YAXPEBD@Z", &stub_zero);
    (void)&stub_one;
    (void)&crt_calloc;
}

}  // namespace outlast::shims::msvcr100
