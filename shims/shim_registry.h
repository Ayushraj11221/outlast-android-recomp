#pragma once

#include "../runtime/cpu_context.h"

#include <string>
#include <unordered_map>

namespace outlast::shims {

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
