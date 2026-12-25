#pragma once

#include "../runtime/cpu_context.h"

#include <cstdint>
#include <string>
#include <unordered_map>

#ifdef __ANDROID__
#include <android/log.h>
#endif

extern "C" void outlast_write_iat_trace_line(const char* line) noexcept __attribute__((weak));

namespace outlast::shims {

inline std::string utf16_to_utf8(const uint16_t* w, size_t max_chars = 4096) {
    std::string out;
    if (w == nullptr) {
        return out;
    }
    for (size_t i = 0; i < max_chars; ++i) {
        const uint32_t c = w[i];
        if (c == 0) {
            break;
        }
        if (c < 0x80) {
            out.push_back(static_cast<char>(c));
        } else if (c < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (c >> 6)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xE0 | (c >> 12)));
            out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        }
    }
    return out;
}

// Size the game is told the screen is, and renders at. Present scales it to the display.
inline constexpr uint32_t kRenderWidth = 1280;
inline constexpr uint32_t kRenderHeight = 720;

inline void trace_shim_msg(const char* tag, const std::string& msg) noexcept {
    std::string line = "[";
    line += (tag != nullptr) ? tag : "SHIM";
    line += "] ";
    for (char ch : msg) {
        if (ch == '\r') continue;
        line.push_back((ch == '\n') ? ' ' : ch);
    }
#ifdef __ANDROID__
    __android_log_print(ANDROID_LOG_INFO, "OutlastNative", "%s", line.c_str());
#endif
    if (outlast_write_iat_trace_line != nullptr) {
        outlast_write_iat_trace_line(line.c_str());
    }
}

inline std::unordered_map<std::string, LiftedFunc>& shim_table() noexcept {
    static std::unordered_map<std::string, LiftedFunc> table;
    return table;
}

inline void register_shim(const char* dll, const char* symbol, LiftedFunc fn) {
    if (dll != nullptr && symbol != nullptr && fn != nullptr) {
        shim_table()[std::string(dll) + "!" + symbol] = fn;
    }
}

inline LiftedFunc lookup_shim(const char* dll, const char* symbol) {
    if (dll == nullptr || symbol == nullptr) {
        return nullptr;
    }
    auto it = shim_table().find(std::string(dll) + "!" + symbol);
    return (it != shim_table().end()) ? it->second : nullptr;
}

}  // namespace outlast::shims
