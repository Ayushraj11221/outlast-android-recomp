#pragma once

#include <cstdio>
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

// Screen size reported to the game and used for the backbuffer: ResX/ResY from the
// [SystemSettings] section of the game's own ini files (user's copy first).
struct RenderSize {
    uint32_t w = 0, h = 0;
};

inline RenderSize read_ini_render_size(const char* path) noexcept {
    RenderSize r;
    std::FILE* f = std::fopen(path, "rb");
    if (f == nullptr) return r;
    bool in_section = false;
    std::string line;
    for (int c = 0; c != EOF;) {
        c = std::fgetc(f);
        if (c == '\n' || c == EOF) {
            if (!line.empty() && line[0] == '[') {
                in_section = line.compare(0, 16, "[SystemSettings]") == 0;
            } else if (in_section) {
                unsigned v = 0;
                if (std::sscanf(line.c_str(), "ResX=%u", &v) == 1) r.w = v;
                if (std::sscanf(line.c_str(), "ResY=%u", &v) == 1) r.h = v;
            }
            line.clear();
        } else if (c > 0 && c < 128 && c != '\r') {  // also skips UTF-16 zero bytes and BOM
            line.push_back(static_cast<char>(c));
        }
    }
    std::fclose(f);
    return r;
}

inline RenderSize render_size() noexcept {
    static const RenderSize size = [] {
        static const char* const kFiles[] = {
            "/sdcard/Outlast/Users/Outlast/Documents/My Games/Outlast/OLGame/Config/OLSystemSettings.ini",
            "/sdcard/Outlast/OLGame/Config/DefaultSystemSettings.ini",
            "/sdcard/Outlast/Engine/Config/BaseSystemSettings.ini",
        };
        for (const char* path : kFiles) {
            const RenderSize r = read_ini_render_size(path);
            if (r.w >= 320 && r.w <= 3840 && r.h >= 240 && r.h <= 2160) return r;
        }
        return RenderSize{1280, 720};
    }();
    return size;
}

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
