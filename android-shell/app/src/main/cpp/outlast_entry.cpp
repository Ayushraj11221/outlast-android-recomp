#include "game_entry.h"

#include "../../../../../runtime/cpu_context.h"
#include "../../../../../shims/dxvk_adreno_backend.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <dlfcn.h>
#include <fstream>
#include <jni.h>
#include <string>

#ifdef __ANDROID__
#include <android/log.h>
#include <android/native_window_jni.h>
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "OutlastRecomp", __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, "OutlastRecomp", __VA_ARGS__)
#else
#define LOGI(...) ((void)0)
#define LOGW(...) ((void)0)
#endif

namespace outlast {
void register_all_lifted_functions() __attribute__((weak));
}  // namespace outlast

namespace outlast::shims {
namespace msvcr100 { void register_msvcr100_shims(); }
namespace user32 { void register_user32_shims(); }
namespace win32_misc { void register_win32_misc_shims(); }
namespace network_offline { void register_network_offline_shims(); }
namespace media_audio { void register_media_audio_shims(); }
namespace graphics { void register_graphics_vulkan_shims(); }
namespace xinput {
void register_haptics_jni_bridge(JNIEnv* env, jobject bridge_instance) noexcept;
void update_gamepad_state(uint16_t buttons, uint8_t lt, uint8_t rt,
                          int16_t lx, int16_t ly, int16_t rx, int16_t ry) noexcept;
}  // namespace xinput
}  // namespace outlast::shims

namespace {

std::atomic<bool> g_running{false};
void* g_vulkan_dl = nullptr;
ANativeWindow* g_window = nullptr;

// Injects bSmoothFrameRate=FALSE and MaxSmoothedFrameRate=120 into UE3 config
// when /sdcard/Download/Outlast/OLGame/Config/ is writable.
void inject_120hz_engine_ini(const char* asset_root) noexcept {
    if (asset_root == nullptr || asset_root[0] == '\0') {
        return;
    }
    const std::string ini_path = std::string(asset_root) + "/OLGame/Config/OLSystemSettings.ini";
    std::ifstream check(ini_path);
    if (!check.good()) {
        return;
    }
    std::string content((std::istreambuf_iterator<char>(check)),
                         std::istreambuf_iterator<char>());
    check.close();

    if (content.find("MaxSmoothedFrameRate=120") != std::string::npos) {
        return;
    }
    std::ofstream out(ini_path, std::ios::app);
    if (out.good()) {
        out << "\n[Engine.GameEngine]\n"
            << "bSmoothFrameRate=FALSE\n"
            << "MinSmoothedFrameRate=60\n"
            << "MaxSmoothedFrameRate=120\n";
    }
}

void preload_vulkan_driver(const char* driver_path) noexcept {
    if (g_vulkan_dl != nullptr) {
        return;
    }
    const char* target = (driver_path != nullptr && driver_path[0] != '\0')
                             ? driver_path
                             : "libvulkan.so";
    g_vulkan_dl = ::dlopen(target, RTLD_NOW | RTLD_GLOBAL);
    if (g_vulkan_dl == nullptr && driver_path != nullptr && driver_path[0] != '\0') {
        LOGW("Custom Vulkan driver %s failed to load (%s); falling back to stock libvulkan.so",
             driver_path, ::dlerror());
        g_vulkan_dl = ::dlopen("libvulkan.so", RTLD_NOW | RTLD_GLOBAL);
    }
}

int16_t norm_to_i16(float v) noexcept {
    const float c = std::clamp(v, -1.0f, 1.0f);
    return static_cast<int16_t>(c * 32767.0f);
}

}  // namespace

extern "C" int32_t Game_Init(ANativeWindow* window,
                             const char* asset_root,
                             const char* vulkan_driver_path,
                             uint32_t width,
                             uint32_t height) {
    if (g_running.load(std::memory_order_acquire)) {
        return 0;
    }

    preload_vulkan_driver(vulkan_driver_path);
    inject_120hz_engine_ini(asset_root);

    if (!outlast::init_virtual_memory()) {
        return -1;
    }

    outlast::shims::msvcr100::register_msvcr100_shims();
    outlast::shims::user32::register_user32_shims();
    outlast::shims::win32_misc::register_win32_misc_shims();
    outlast::shims::network_offline::register_network_offline_shims();
    outlast::shims::media_audio::register_media_audio_shims();
    outlast::shims::graphics::register_graphics_vulkan_shims();
    if (outlast::register_all_lifted_functions != nullptr) {
        outlast::register_all_lifted_functions();
    }

    outlast::gfx::AdrenoConfig cfg{};
    cfg.width = (width > 0) ? width : 1920U;
    cfg.height = (height > 0) ? height : 1080U;
    cfg.target_refresh_hz = 120U;
    if (!outlast::gfx::AdrenoVulkanBackend::instance().initialize(window, cfg)) {
        LOGW("AdrenoVulkanBackend initialization deferred/failed (head-less fallback)");
    }

    g_window = window;
    g_running.store(true, std::memory_order_release);
    LOGI("Game_Init complete (%ux%u @120Hz)", cfg.width, cfg.height);
    return 0;
}

extern "C" void Game_TickFrame(double delta_seconds) {
    (void)delta_seconds;
    if (!g_running.load(std::memory_order_acquire)) {
        return;
    }
    auto& backend = outlast::gfx::AdrenoVulkanBackend::instance();
    uint32_t img_idx = 0;
    if (backend.is_initialized() && backend.begin_frame(img_idx)) {
        (void)backend.present_frame(img_idx);
    }
}

extern "C" void Game_OnInputEvent(const GameInputEvent* event) {
    if (event == nullptr) {
        return;
    }
    if (event->type == GAME_INPUT_GAMEPAD_STATE) {
        outlast::shims::xinput::update_gamepad_state(
            static_cast<uint16_t>(event->buttons),
            event->lt,
            event->rt,
            norm_to_i16(event->x),
            norm_to_i16(event->y),
            norm_to_i16(event->rx),
            norm_to_i16(event->ry));
    }
}

extern "C" void Game_Shutdown(void) {
    if (!g_running.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    outlast::gfx::AdrenoVulkanBackend::instance().shutdown();
    outlast::shutdown_virtual_memory();
    if (g_window != nullptr) {
#ifdef __ANDROID__
        ANativeWindow_release(g_window);
#endif
        g_window = nullptr;
    }
}

extern "C" JNIEXPORT jint JNICALL
Java_com_outlast_recomp_MainActivity_nativeInit(
    JNIEnv* env, jobject thiz, jobject surface,
    jstring j_asset_root, jstring j_driver_path, jint width, jint height) {
    (void)thiz;
    ANativeWindow* win = nullptr;
#ifdef __ANDROID__
    if (surface != nullptr) {
        win = ANativeWindow_fromSurface(env, surface);
    }
#else
    (void)surface;
#endif
    const char* asset_root = (j_asset_root != nullptr) ? env->GetStringUTFChars(j_asset_root, nullptr) : "";
    const char* driver_path = (j_driver_path != nullptr) ? env->GetStringUTFChars(j_driver_path, nullptr) : "";

    const jint rc = Game_Init(win, asset_root, driver_path,
                              static_cast<uint32_t>(width), static_cast<uint32_t>(height));

    if (j_asset_root != nullptr) {
        env->ReleaseStringUTFChars(j_asset_root, asset_root);
    }
    if (j_driver_path != nullptr) {
        env->ReleaseStringUTFChars(j_driver_path, driver_path);
    }
    return rc;
}

extern "C" JNIEXPORT void JNICALL
Java_com_outlast_recomp_MainActivity_nativeTickFrame(
    JNIEnv* env, jobject thiz, jdouble delta_seconds) {
    (void)env;
    (void)thiz;
    Game_TickFrame(static_cast<double>(delta_seconds));
}

extern "C" JNIEXPORT void JNICALL
Java_com_outlast_recomp_MainActivity_nativeOnInputEvent(
    JNIEnv* env, jobject thiz, jint type, jint code,
    jfloat x, jfloat y, jfloat rx, jfloat ry,
    jint buttons, jint lt, jint rt) {
    (void)env;
    (void)thiz;
    GameInputEvent ev{};
    ev.type = static_cast<int32_t>(type);
    ev.code = static_cast<int32_t>(code);
    ev.x = static_cast<float>(x);
    ev.y = static_cast<float>(y);
    ev.rx = static_cast<float>(rx);
    ev.ry = static_cast<float>(ry);
    ev.buttons = static_cast<uint32_t>(buttons);
    ev.lt = static_cast<uint8_t>(std::clamp<int>(lt, 0, 255));
    ev.rt = static_cast<uint8_t>(std::clamp<int>(rt, 0, 255));
    Game_OnInputEvent(&ev);
}

extern "C" JNIEXPORT void JNICALL
Java_com_outlast_recomp_MainActivity_nativeShutdown(JNIEnv* env, jobject thiz) {
    (void)env;
    (void)thiz;
    Game_Shutdown();
}

extern "C" JNIEXPORT void JNICALL
Java_com_outlast_recomp_HapticsBridge_nativeRegisterBridge(JNIEnv* env, jobject thiz) {
    outlast::shims::xinput::register_haptics_jni_bridge(env, thiz);
}
