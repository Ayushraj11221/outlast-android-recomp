#include "shim_registry.h"

#include <cstdint>

namespace outlast::shims::network {

namespace {

constexpr uint64_t kWsaEnetDown = 10050ULL;  // WSAENETDOWN
constexpr uint64_t kSocketError = 0xFFFFFFFFFFFFFFFFULL;

void stub_zero(CPUContext* ctx) noexcept { ctx->rax = 0; }
void stub_socket_error(CPUContext* ctx) noexcept { ctx->rax = kSocketError; }
void stub_wsa_error(CPUContext* ctx) noexcept { ctx->rax = kWsaEnetDown; }

}  // namespace

void register_network_offline_shims() {
    // WSOCK32.DLL (25 ordinals) - offline stubs
    static constexpr const char* kWsock32[] = {
        "Ordinal_1", "Ordinal_2", "Ordinal_3", "Ordinal_4", "Ordinal_6",
        "Ordinal_7", "Ordinal_8", "Ordinal_9", "Ordinal_10", "Ordinal_12",
        "Ordinal_13", "Ordinal_14", "Ordinal_15", "Ordinal_16", "Ordinal_17",
        "Ordinal_18", "Ordinal_19", "Ordinal_20", "Ordinal_21", "Ordinal_23",
        "Ordinal_52", "Ordinal_57", "Ordinal_111", "Ordinal_115", "Ordinal_116"
    };
    for (const char* s : kWsock32) {
        register_shim("WSOCK32.DLL", s, &stub_socket_error);
    }

    // WS2_32.DLL (2)
    register_shim("WS2_32.DLL", "getnameinfo", &stub_wsa_error);
    register_shim("WS2_32.DLL", "Ordinal_151", &stub_wsa_error);

    // WININET.DLL (14) - offline stubs
    static constexpr const char* kWininet[] = {
        "InternetConnectW", "InternetGetLastResponseInfoW", "InternetCloseHandle",
        "HttpQueryInfoW", "InternetReadFile", "InternetSetStatusCallbackW",
        "InternetOpenW", "InternetCheckConnectionW", "InternetAttemptConnect",
        "InternetGetConnectedState", "HttpSendRequestW", "InternetCrackUrlW",
        "InternetSetOptionW", "HttpOpenRequestW"
    };
    for (const char* s : kWininet) {
        register_shim("WININET.DLL", s, &stub_zero);
    }
}

}  // namespace outlast::shims::network
