#include "shim_registry.h"

#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>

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
    std::memcpy(mem_translate(ctx->rcx), mem_translate(ctx->rdx), static_cast<size_t>(ctx->r8));
    ctx->rax = ctx->rcx;
}
void crt_memmove(CPUContext* ctx) noexcept {
    std::memmove(mem_translate(ctx->rcx), mem_translate(ctx->rdx), static_cast<size_t>(ctx->r8));
    ctx->rax = ctx->rcx;
}
void crt_memset(CPUContext* ctx) noexcept {
    std::memset(mem_translate(ctx->rcx), static_cast<int>(ctx->rdx), static_cast<size_t>(ctx->r8));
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
void crt_abort(CPUContext* ctx) noexcept { (void)ctx; std::abort(); }
void crt_exit(CPUContext* ctx) noexcept { std::exit(static_cast<int>(ctx->rcx)); }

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

    // Remaining MSVCR100 & MSVCP100 symbols registered as clean stubs
    static constexpr const char* kStubZeroSyms[] = {
        "??0exception@std@@QEAA@AEBQEBD@Z", "?what@exception@std@@UEBAPEBDXZ",
        "??1exception@std@@UEAA@XZ", "??0exception@std@@QEAA@AEBV01@@Z",
        "_beginthreadex", "_endthreadex", "_strtoui64", "_itoa_s", "strtod",
        "localeconv", "_wcsicoll", "wcscoll", "rewind", "fwrite", "fseek",
        "_wstat64", "strtoul", "_ftime64", "strtol", "strspn", "strcspn",
        "modf", "strtok_s", "getenv_s", "sscanf_s", "sscanf", "getenv",
        "_unlock", "__dllonexit", "_lock", "_onexit", "?terminate@@YAXXZ",
        "_amsg_exit", "_isnan", "_fpclass", "fread", "ftell", "_fseeki64",
        "_vsnprintf", "wcsncmp", "_wfopen_s", "fclose", "_set_abort_behavior",
        "_vsnprintf_s", "_vsnwprintf_s", "__C_specific_handler", "wprintf",
        "_wtoi64", "_stricmp", "wcstoul", "swscanf_s", "strcat_s", "strcpy_s",
        "wcscat_s", "wcscpy_s", "qsort", "strncpy_s", "wcsncpy_s",
        "_wstrtime_s", "_wstrdate_s", "_wcsnicmp", "wcstod", "_wtof",
        "wcsrchr", "wcschr", "wcsstr", "_wstat64i32", "_gmtime64_s",
        "_wutime64", "_CxxThrowException", "ldexp", "__CxxFrameHandler3",
        "_wtoi", "_wcsicmp", "_purecall", "frexp", "_vsnwprintf",
        "iswpunct", "__iob_func", "strncpy", "sprintf",
        "_set_invalid_parameter_handler", "fgets", "fflush",
        "_set_purecall_handler", "printf", "__getmainargs", "_XcptFilter",
        "_ismbblead", "_cexit", "_acmdln", "_initterm", "_initterm_e",
        "_configthreadlocale", "__setusermatherr", "_commode", "_fmode",
        "__set_app_type", "__crt_debugger_hook",
        "?_type_info_dtor_internal_method@type_info@@QEAAXXZ",
        "longjmp", "_setjmp", "_finite", "_wmkdir", "_wcstoui64",
        "_snprintf", "wcsncat_s", "swprintf_s", "wcsnlen", "vswprintf_s",
        "sprintf_s", "swscanf", "fprintf"
    };
    for (const char* sym : kStubZeroSyms) {
        register_shim("MSVCR100.DLL", sym, &stub_zero);
    }

    register_shim("MSVCP100.DLL", "?_Xout_of_range@std@@YAXPEBD@Z", &stub_zero);
    register_shim("MSVCP100.DLL", "?_Orphan_all@_Container_base0@std@@QEAAXXZ", &stub_zero);
    register_shim("MSVCP100.DLL", "?_Xlength_error@std@@YAXPEBD@Z", &stub_zero);
    (void)&stub_one;
    (void)&crt_calloc;
}

}  // namespace outlast::shims::msvcr100
