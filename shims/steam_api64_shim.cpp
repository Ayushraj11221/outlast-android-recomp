#include "../runtime/cpu_context.h"

#include <cstdint>

namespace outlast::shims::steam {

// Dummy vtable of no-op/zero-returning methods so UE3 Steam interface calls
// never dereference null pointers when Steam is stubbed offline.
static uint64_t dummy_steam_method() noexcept {
    return 0;
}

static uintptr_t g_dummy_vtable[64] = {
    reinterpret_cast<uintptr_t>(&dummy_steam_method), reinterpret_cast<uintptr_t>(&dummy_steam_method),
    reinterpret_cast<uintptr_t>(&dummy_steam_method), reinterpret_cast<uintptr_t>(&dummy_steam_method),
    reinterpret_cast<uintptr_t>(&dummy_steam_method), reinterpret_cast<uintptr_t>(&dummy_steam_method),
    reinterpret_cast<uintptr_t>(&dummy_steam_method), reinterpret_cast<uintptr_t>(&dummy_steam_method),
    reinterpret_cast<uintptr_t>(&dummy_steam_method), reinterpret_cast<uintptr_t>(&dummy_steam_method),
    reinterpret_cast<uintptr_t>(&dummy_steam_method), reinterpret_cast<uintptr_t>(&dummy_steam_method),
    reinterpret_cast<uintptr_t>(&dummy_steam_method), reinterpret_cast<uintptr_t>(&dummy_steam_method),
    reinterpret_cast<uintptr_t>(&dummy_steam_method), reinterpret_cast<uintptr_t>(&dummy_steam_method),
    reinterpret_cast<uintptr_t>(&dummy_steam_method), reinterpret_cast<uintptr_t>(&dummy_steam_method),
    reinterpret_cast<uintptr_t>(&dummy_steam_method), reinterpret_cast<uintptr_t>(&dummy_steam_method),
    reinterpret_cast<uintptr_t>(&dummy_steam_method), reinterpret_cast<uintptr_t>(&dummy_steam_method),
    reinterpret_cast<uintptr_t>(&dummy_steam_method), reinterpret_cast<uintptr_t>(&dummy_steam_method),
    reinterpret_cast<uintptr_t>(&dummy_steam_method), reinterpret_cast<uintptr_t>(&dummy_steam_method),
    reinterpret_cast<uintptr_t>(&dummy_steam_method), reinterpret_cast<uintptr_t>(&dummy_steam_method),
    reinterpret_cast<uintptr_t>(&dummy_steam_method), reinterpret_cast<uintptr_t>(&dummy_steam_method),
    reinterpret_cast<uintptr_t>(&dummy_steam_method), reinterpret_cast<uintptr_t>(&dummy_steam_method),
    reinterpret_cast<uintptr_t>(&dummy_steam_method), reinterpret_cast<uintptr_t>(&dummy_steam_method),
    reinterpret_cast<uintptr_t>(&dummy_steam_method), reinterpret_cast<uintptr_t>(&dummy_steam_method),
    reinterpret_cast<uintptr_t>(&dummy_steam_method), reinterpret_cast<uintptr_t>(&dummy_steam_method),
    reinterpret_cast<uintptr_t>(&dummy_steam_method), reinterpret_cast<uintptr_t>(&dummy_steam_method),
    reinterpret_cast<uintptr_t>(&dummy_steam_method), reinterpret_cast<uintptr_t>(&dummy_steam_method),
    reinterpret_cast<uintptr_t>(&dummy_steam_method), reinterpret_cast<uintptr_t>(&dummy_steam_method),
    reinterpret_cast<uintptr_t>(&dummy_steam_method), reinterpret_cast<uintptr_t>(&dummy_steam_method),
    reinterpret_cast<uintptr_t>(&dummy_steam_method), reinterpret_cast<uintptr_t>(&dummy_steam_method),
    reinterpret_cast<uintptr_t>(&dummy_steam_method), reinterpret_cast<uintptr_t>(&dummy_steam_method),
    reinterpret_cast<uintptr_t>(&dummy_steam_method), reinterpret_cast<uintptr_t>(&dummy_steam_method),
    reinterpret_cast<uintptr_t>(&dummy_steam_method), reinterpret_cast<uintptr_t>(&dummy_steam_method),
    reinterpret_cast<uintptr_t>(&dummy_steam_method), reinterpret_cast<uintptr_t>(&dummy_steam_method),
    reinterpret_cast<uintptr_t>(&dummy_steam_method), reinterpret_cast<uintptr_t>(&dummy_steam_method),
    reinterpret_cast<uintptr_t>(&dummy_steam_method), reinterpret_cast<uintptr_t>(&dummy_steam_method),
    reinterpret_cast<uintptr_t>(&dummy_steam_method), reinterpret_cast<uintptr_t>(&dummy_steam_method),
    reinterpret_cast<uintptr_t>(&dummy_steam_method), reinterpret_cast<uintptr_t>(&dummy_steam_method),
};

struct DummySteamInterface {
    uintptr_t* vtable = g_dummy_vtable;
};

static DummySteamInterface g_dummy_interface;

static inline uint64_t dummy_iface_ptr() noexcept {
    return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&g_dummy_interface));
}

// All 24 STEAM_API64.DLL imports from OLGame.exe
void SteamAPI_Init(CPUContext* ctx) noexcept { ctx->rax = 1; }
void SteamAPI_Shutdown(CPUContext* ctx) noexcept { ctx->rax = 0; }
void SteamAPI_RunCallbacks(CPUContext* ctx) noexcept { ctx->rax = 0; }
void SteamAPI_RestartAppIfNecessary(CPUContext* ctx) noexcept { ctx->rax = 0; }
void SteamAPI_RegisterCallback(CPUContext* ctx) noexcept { ctx->rax = 0; }
void SteamAPI_UnregisterCallback(CPUContext* ctx) noexcept { ctx->rax = 0; }

void SteamUtils(CPUContext* ctx) noexcept { ctx->rax = dummy_iface_ptr(); }
void SteamUser(CPUContext* ctx) noexcept { ctx->rax = dummy_iface_ptr(); }
void SteamFriends(CPUContext* ctx) noexcept { ctx->rax = dummy_iface_ptr(); }
void SteamRemoteStorage(CPUContext* ctx) noexcept { ctx->rax = dummy_iface_ptr(); }
void SteamUserStats(CPUContext* ctx) noexcept { ctx->rax = dummy_iface_ptr(); }
void SteamMatchmakingServers(CPUContext* ctx) noexcept { ctx->rax = dummy_iface_ptr(); }
void SteamApps(CPUContext* ctx) noexcept { ctx->rax = dummy_iface_ptr(); }
void SteamNetworking(CPUContext* ctx) noexcept { ctx->rax = dummy_iface_ptr(); }
void SteamMatchmaking(CPUContext* ctx) noexcept { ctx->rax = dummy_iface_ptr(); }

void SteamGameServer_Init(CPUContext* ctx) noexcept { ctx->rax = 0; }
void SteamGameServer_Shutdown(CPUContext* ctx) noexcept { ctx->rax = 0; }
void SteamGameServer_RunCallbacks(CPUContext* ctx) noexcept { ctx->rax = 0; }
void SteamGameServer_BSecure(CPUContext* ctx) noexcept { ctx->rax = 0; }
void SteamGameServer_GetSteamID(CPUContext* ctx) noexcept { ctx->rax = 0; }
void SteamGameServer(CPUContext* ctx) noexcept { ctx->rax = dummy_iface_ptr(); }
void SteamGameServerStats(CPUContext* ctx) noexcept { ctx->rax = dummy_iface_ptr(); }
void SteamGameServerNetworking(CPUContext* ctx) noexcept { ctx->rax = dummy_iface_ptr(); }
void SteamGameServerUtils(CPUContext* ctx) noexcept { ctx->rax = dummy_iface_ptr(); }

}  // namespace outlast::shims::steam
