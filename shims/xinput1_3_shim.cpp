#include "../runtime/cpu_context.h"
#include "shim_registry.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>

#if __has_include(<jni.h>)
#include <jni.h>
#define OUTLAST_HAS_JNI 1
#else
#define OUTLAST_HAS_JNI 0
#endif

namespace outlast::shims::xinput {

namespace {

constexpr uint32_t kErrorSuccess = 0;
constexpr uint32_t kErrorDeviceNotConnected = 1167;

// Android VibrationEffect.Composition LRA primitive IDs (API 30+/31+)
constexpr int32_t kPrimitiveClick = 1;     // PRIMITIVE_CLICK (high-freq sharp transient)
constexpr int32_t kPrimitiveTick = 2;      // PRIMITIVE_TICK (high-freq light transient)
constexpr int32_t kPrimitiveLowTick = 7;   // PRIMITIVE_LOW_TICK (low-freq subtle heartbeat)
constexpr int32_t kPrimitiveThud = 8;      // PRIMITIVE_THUD (low-freq heavy impact)

// Android VibrationAttributes.USAGE_GAME
constexpr int32_t kUsageGame = 19;

struct alignas(2) XInputGamepad {
    uint16_t wButtons = 0;
    uint8_t bLeftTrigger = 0;
    uint8_t bRightTrigger = 0;
    int16_t sThumbLX = 0;
    int16_t sThumbLY = 0;
    int16_t sThumbRX = 0;
    int16_t sThumbRY = 0;
};

struct XInputState {
    uint32_t dwPacketNumber = 0;
    XInputGamepad Gamepad{};
};

struct XInputVibration {
    uint16_t wLeftMotorSpeed = 0;
    uint16_t wRightMotorSpeed = 0;
};

using HapticsCallback = void (*)(int32_t primitive_id, float scale, int32_t usage_flags) noexcept;

struct HapticsBridgeState {
    std::mutex mutex;
    HapticsCallback custom_cb = nullptr;
    std::atomic<uint32_t> packet_counter{1};
    XInputGamepad current_pad{};
#if OUTLAST_HAS_JNI
    JavaVM* jvm = nullptr;
    jobject bridge_obj = nullptr;
    jmethodID on_lra_primitive_mid = nullptr;
#endif
};

HapticsBridgeState g_haptics;

inline void dispatch_lra_primitive(int32_t primitive_id, float scale) noexcept {
    if (scale <= 0.01f) {
        return;
    }
    const float clamped = std::clamp(scale, 0.0f, 1.0f);

    if (g_haptics.custom_cb != nullptr) {
        g_haptics.custom_cb(primitive_id, clamped, kUsageGame);
        return;
    }

#if OUTLAST_HAS_JNI
    std::lock_guard<std::mutex> lock(g_haptics.mutex);
    if (g_haptics.jvm == nullptr || g_haptics.bridge_obj == nullptr ||
        g_haptics.on_lra_primitive_mid == nullptr) {
        return;
    }
    JNIEnv* env = nullptr;
    bool attached = false;
    jint res = g_haptics.jvm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
    if (res == JNI_EDETACHED) {
        if (g_haptics.jvm->AttachCurrentThread(&env, nullptr) != JNI_OK) {
            return;
        }
        attached = true;
    } else if (res != JNI_OK || env == nullptr) {
        return;
    }

    // Java signature: void onLraPrimitive(int primitiveId, float scale, int usage)
    env->CallVoidMethod(g_haptics.bridge_obj, g_haptics.on_lra_primitive_mid,
                        static_cast<jint>(primitive_id),
                        static_cast<jfloat>(clamped),
                        static_cast<jint>(kUsageGame));

    if (attached) {
        g_haptics.jvm->DetachCurrentThread();
    }
#endif
}

}  // namespace

void register_haptics_callback(HapticsCallback cb) noexcept {
    std::lock_guard<std::mutex> lock(g_haptics.mutex);
    g_haptics.custom_cb = cb;
}

#if OUTLAST_HAS_JNI
void register_haptics_jni_bridge(JNIEnv* env, jobject bridge_instance) noexcept {
    if (env == nullptr || bridge_instance == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_haptics.mutex);
    env->GetJavaVM(&g_haptics.jvm);
    if (g_haptics.bridge_obj != nullptr) {
        env->DeleteGlobalRef(g_haptics.bridge_obj);
        g_haptics.bridge_obj = nullptr;
    }
    g_haptics.bridge_obj = env->NewGlobalRef(bridge_instance);
    jclass cls = env->GetObjectClass(bridge_instance);
    if (cls != nullptr) {
        g_haptics.on_lra_primitive_mid =
            env->GetMethodID(cls, "onLraPrimitive", "(IFI)V");
        env->DeleteLocalRef(cls);
    }
}
#endif

void update_gamepad_state(uint16_t buttons, uint8_t lt, uint8_t rt,
                          int16_t lx, int16_t ly, int16_t rx, int16_t ry) noexcept {
    std::lock_guard<std::mutex> lock(g_haptics.mutex);
    g_haptics.current_pad.wButtons = buttons;
    g_haptics.current_pad.bLeftTrigger = lt;
    g_haptics.current_pad.bRightTrigger = rt;
    g_haptics.current_pad.sThumbLX = lx;
    g_haptics.current_pad.sThumbLY = ly;
    g_haptics.current_pad.sThumbRX = rx;
    g_haptics.current_pad.sThumbRY = ry;
    g_haptics.packet_counter.fetch_add(1, std::memory_order_relaxed);
}

// Win64 XInputGetState(DWORD dwUserIndex, XINPUT_STATE* pState)
void XInputGetState(CPUContext* ctx) noexcept {
    const uint32_t user_index = static_cast<uint32_t>(ctx->rcx);
    const uint64_t state_va = ctx->rdx;

    if (user_index != 0) {
        ctx->rax = kErrorDeviceNotConnected;
        return;
    }
    if (state_va == 0) {
        ctx->rax = 87;  // ERROR_INVALID_PARAMETER
        return;
    }

    XInputState out{};
    {
        std::lock_guard<std::mutex> lock(g_haptics.mutex);
        out.dwPacketNumber = g_haptics.packet_counter.load(std::memory_order_relaxed);
        out.Gamepad = g_haptics.current_pad;
    }
    mem_write<XInputState>(state_va, out);
    ctx->rax = kErrorSuccess;
}

// Win64 XInputSetState(DWORD dwUserIndex, XINPUT_VIBRATION* pVibration)
// Maps wLeftMotorSpeed -> PRIMITIVE_THUD / PRIMITIVE_LOW_TICK
// Maps wRightMotorSpeed -> PRIMITIVE_CLICK / PRIMITIVE_TICK (USAGE_GAME)
void XInputSetState(CPUContext* ctx) noexcept {
    const uint32_t user_index = static_cast<uint32_t>(ctx->rcx);
    const uint64_t vibration_va = ctx->rdx;

    if (user_index != 0) {
        ctx->rax = kErrorDeviceNotConnected;
        return;
    }
    if (vibration_va == 0) {
        ctx->rax = 87;  // ERROR_INVALID_PARAMETER
        return;
    }

    const XInputVibration vib = mem_read<XInputVibration>(vibration_va);
    const float left_norm = static_cast<float>(vib.wLeftMotorSpeed) / 65535.0f;
    const float right_norm = static_cast<float>(vib.wRightMotorSpeed) / 65535.0f;

    if (left_norm > 0.02f) {
        const int32_t low_prim = (left_norm >= 0.45f) ? kPrimitiveThud : kPrimitiveLowTick;
        dispatch_lra_primitive(low_prim, left_norm);
    }
    if (right_norm > 0.02f) {
        const int32_t high_prim = (right_norm >= 0.45f) ? kPrimitiveClick : kPrimitiveTick;
        dispatch_lra_primitive(high_prim, right_norm);
    }

    ctx->rax = kErrorSuccess;
}

void XInputGetCapabilities(CPUContext* ctx) noexcept { ctx->rax = kErrorDeviceNotConnected; }
void XInputEnable(CPUContext* ctx) noexcept { ctx->rax = 0; }

void register_xinput_shims() {
    // The game imports xinput1_3 by ordinal: 2=GetState, 3=SetState, 4=GetCapabilities, 5=Enable.
    register_shim("XINPUT1_3.DLL", "XInputGetState", &XInputGetState);
    register_shim("XINPUT1_3.DLL", "XInputSetState", &XInputSetState);
    register_shim("XINPUT1_3.DLL", "Ordinal_2", &XInputGetState);
    register_shim("XINPUT1_3.DLL", "Ordinal_3", &XInputSetState);
    register_shim("XINPUT1_3.DLL", "Ordinal_4", &XInputGetCapabilities);
    register_shim("XINPUT1_3.DLL", "Ordinal_5", &XInputEnable);
}

}  // namespace outlast::shims::xinput
