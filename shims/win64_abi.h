#pragma once

#include "../runtime/cpu_context.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

namespace outlast::win64 {

using WCHAR = char16_t;
using LPCWSTR = const WCHAR*;
using LPWSTR = WCHAR*;
static_assert(sizeof(WCHAR) == 2, "Windows WCHAR must be 16-bit UTF-16");

inline std::string utf16_to_utf8(const WCHAR* w, size_t max_chars = 8192) {
    std::string out;
    if (w == nullptr) {
        return out;
    }
    for (size_t i = 0; i < max_chars; ++i) {
        const uint32_t c = static_cast<uint32_t>(w[i]);
        if (c == 0) {
            break;
        }
        if (c >= 0xD800U && c <= 0xDBFFU && i + 1 < max_chars) {
            const uint32_t lo = static_cast<uint32_t>(w[i + 1]);
            if (lo >= 0xDC00U && lo <= 0xDFFFU) {
                const uint32_t cp = 0x10000U + (((c - 0xD800U) << 10) | (lo - 0xDC00U));
                out.push_back(static_cast<char>(0xF0U | (cp >> 18)));
                out.push_back(static_cast<char>(0x80U | ((cp >> 12) & 0x3FU)));
                out.push_back(static_cast<char>(0x80U | ((cp >> 6) & 0x3FU)));
                out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
                ++i;
                continue;
            }
        }
        if (c < 0x80U) {
            out.push_back(static_cast<char>(c));
        } else if (c < 0x800U) {
            out.push_back(static_cast<char>(0xC0U | (c >> 6)));
            out.push_back(static_cast<char>(0x80U | (c & 0x3FU)));
        } else {
            out.push_back(static_cast<char>(0xE0U | (c >> 12)));
            out.push_back(static_cast<char>(0x80U | ((c >> 6) & 0x3FU)));
            out.push_back(static_cast<char>(0x80U | (c & 0x3FU)));
        }
    }
    return out;
}

inline size_t utf8_to_utf16(std::string_view utf8, WCHAR* dst, size_t cap_units) noexcept {
    size_t n = 0;
    const size_t limit = (cap_units > 0) ? (cap_units - 1) : 0;
    const auto* s = reinterpret_cast<const uint8_t*>(utf8.data());
    const size_t len = utf8.size();
    for (size_t i = 0; i < len;) {
        uint32_t cp = 0;
        const uint8_t b0 = s[i];
        if (b0 < 0x80U) {
            cp = b0;
            i += 1;
        } else if ((b0 & 0xE0U) == 0xC0U && i + 1 < len) {
            cp = ((b0 & 0x1FU) << 6) | (s[i + 1] & 0x3FU);
            i += 2;
        } else if ((b0 & 0xF0U) == 0xE0U && i + 2 < len) {
            cp = ((b0 & 0x0FU) << 12) | ((s[i + 1] & 0x3FU) << 6) | (s[i + 2] & 0x3FU);
            i += 3;
        } else if ((b0 & 0xF8U) == 0xF0U && i + 3 < len) {
            cp = ((b0 & 0x07U) << 18) | ((s[i + 1] & 0x3FU) << 12) |
                 ((s[i + 2] & 0x3FU) << 6) | (s[i + 3] & 0x3FU);
            i += 4;
        } else {
            cp = '?';
            i += 1;
        }

        if (cp <= 0xFFFFU) {
            if (dst != nullptr && n < limit) {
                dst[n] = static_cast<WCHAR>(cp);
            }
            ++n;
        } else {
            const uint32_t v = cp - 0x10000U;
            if (dst != nullptr && n + 1 < limit) {
                dst[n] = static_cast<WCHAR>(0xD800U + (v >> 10));
                dst[n + 1] = static_cast<WCHAR>(0xDC00U + (v & 0x3FFU));
            }
            n += 2;
        }
    }
    if (dst != nullptr && cap_units > 0) {
        dst[std::min(n, limit)] = u'\0';
    }
    return n;
}

inline uint64_t raw_gpr_arg(const CPUContext* ctx, size_t idx) noexcept {
    switch (idx) {
        case 0: return ctx->rcx;
        case 1: return ctx->rdx;
        case 2: return ctx->r8;
        case 3: return ctx->r9;
        default:
            return (ctx->rsp != 0)
                ? mem_read<uint64_t>(ctx->rsp + 0x28ULL + (idx - 4) * 8ULL)
                : 0ULL;
    }
}

template <typename T>
inline T win64_arg(const CPUContext* ctx, size_t idx) noexcept {
    using Base = std::remove_cv_t<std::remove_pointer_t<T>>;
    static_assert(!std::is_same_v<Base, wchar_t>,
                  "Use win64::WCHAR (char16_t) instead of 4-byte wchar_t on Android");
    if constexpr (std::is_same_v<T, float>) {
        if (idx < 4) return ctx->xmm[idx].f32[0];
        const uint32_t bits = static_cast<uint32_t>(raw_gpr_arg(ctx, idx));
        float f = 0.0f;
        std::memcpy(&f, &bits, sizeof(f));
        return f;
    } else if constexpr (std::is_same_v<T, double>) {
        if (idx < 4) return ctx->xmm[idx].f64[0];
        const uint64_t bits = raw_gpr_arg(ctx, idx);
        double d = 0.0;
        std::memcpy(&d, &bits, sizeof(d));
        return d;
    } else if constexpr (std::is_pointer_v<T>) {
        const uint64_t va = raw_gpr_arg(ctx, idx);
        return (va != 0) ? reinterpret_cast<T>(mem_translate(va)) : nullptr;
    } else {
        return static_cast<T>(raw_gpr_arg(ctx, idx));
    }
}

template <typename R>
inline void win64_ret(CPUContext* ctx, R val) noexcept {
    if constexpr (std::is_same_v<R, float>) {
        ctx->xmm[0].f32[0] = val;
    } else if constexpr (std::is_same_v<R, double>) {
        ctx->xmm[0].f64[0] = val;
    } else if constexpr (std::is_pointer_v<R>) {
        ctx->rax = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(val));
    } else {
        ctx->rax = static_cast<uint64_t>(val);
    }
}

namespace detail {
template <typename Sig>
struct FnTraits;

template <typename R, typename... Args>
struct FnTraits<R (*)(Args...)> {
    using Ret = R;
    using Tuple = std::tuple<Args...>;
};

template <typename R, typename... Args>
struct FnTraits<R (*)(Args...) noexcept> {
    using Ret = R;
    using Tuple = std::tuple<Args...>;
};

template <auto Fn, typename Tuple, size_t... Is>
inline decltype(auto) invoke_with_ctx(CPUContext* ctx, std::index_sequence<Is...>) {
    return Fn(win64_arg<std::tuple_element_t<Is, Tuple>>(ctx, Is)...);
}
}  // namespace detail

template <auto Fn>
void win64_wrap(CPUContext* ctx) noexcept {
    using Traits = detail::FnTraits<decltype(+Fn)>;
    using Tuple = typename Traits::Tuple;
    constexpr size_t N = std::tuple_size_v<Tuple>;
    if constexpr (std::is_void_v<typename Traits::Ret>) {
        detail::invoke_with_ctx<Fn, Tuple>(ctx, std::make_index_sequence<N>{});
        ctx->rax = 0;
    } else {
        auto r = detail::invoke_with_ctx<Fn, Tuple>(ctx, std::make_index_sequence<N>{});
        win64_ret(ctx, r);
    }
}

}  // namespace outlast::win64
