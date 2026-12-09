#include "game_entry.h"

#include "../../../../../runtime/cpu_context.h"
#include "../../../../../shims/dxvk_adreno_backend.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <fstream>
#include <jni.h>
#include <mutex>
#include <string>
#include <sys/stat.h>

#ifdef __ANDROID__
#include <android/log.h>
#include <android/native_window_jni.h>
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "OutlastNative", __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, "OutlastNative", __VA_ARGS__)
#else
#define LOGI(...) ((void)0)
#define LOGW(...) ((void)0)
#endif

namespace outlast {
void register_all_lifted_functions() __attribute__((weak));
}  // namespace outlast

namespace outlast::shims {
namespace kernel32 { void set_asset_root(const char* root) noexcept; }
namespace msvcr100 { void register_msvcr100_shims(); }
namespace user32 { void register_user32_shims(); }
namespace win32_misc { void register_win32_misc_shims(); }
namespace network { void register_network_offline_shims(); }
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
std::atomic<uint64_t> g_frame_count{0};
std::atomic<uint32_t> g_fps{0};
void* g_vulkan_dl = nullptr;
ANativeWindow* g_window = nullptr;

std::mutex g_telemetry_mutex;
std::string g_mounted_root = "/sdcard/Download/Outlast";
std::string g_active_driver = "libvulkan.so";
auto g_fps_window_start = std::chrono::steady_clock::now();
uint64_t g_fps_window_frames = 0;

bool dir_exists(const char* path) noexcept {
    if (path == nullptr || path[0] == '\0') {
        return false;
    }
    struct stat st{};
    return ::stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

std::string detect_asset_root(const char* hint) noexcept {
    if (dir_exists("/sdcard/Outlast/OLGame") || dir_exists("/sdcard/Outlast")) {
        return "/sdcard/Outlast";
    }
    if (hint != nullptr && hint[0] != '\0' && dir_exists(hint)) {
        return std::string(hint);
    }
    if (dir_exists("/sdcard/Download/Outlast/OLGame") || dir_exists("/sdcard/Download/Outlast")) {
        return "/sdcard/Download/Outlast";
    }
    return "/sdcard/Outlast (not mounted)";
}

// Injects bSmoothFrameRate=FALSE and MaxSmoothedFrameRate=120 into UE3 config
// when <asset_root>/OLGame/Config/ is writable.
void inject_120hz_engine_ini(const std::string& asset_root) noexcept {
    const std::string ini_path = asset_root + "/OLGame/Config/OLSystemSettings.ini";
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
        LOGI("Injected 120Hz config into %s", ini_path.c_str());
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
        LOGW("Custom Vulkan driver %s failed (%s); falling back to stock libvulkan.so",
             driver_path, ::dlerror());
        target = "libvulkan.so";
        g_vulkan_dl = ::dlopen(target, RTLD_NOW | RTLD_GLOBAL);
    }
    {
        std::lock_guard<std::mutex> lock(g_telemetry_mutex);
        const std::string full(target);
        const size_t slash = full.find_last_of('/');
        g_active_driver = (slash != std::string::npos) ? full.substr(slash + 1) : full;
    }
    LOGI("Vulkan driver loaded: %s (handle=%p)", target, g_vulkan_dl);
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

    LOGI("Game_Init starting (%ux%u, window=%p)", width, height, static_cast<void*>(window));
    preload_vulkan_driver(vulkan_driver_path);

    const std::string resolved_root = detect_asset_root(asset_root);
    {
        std::lock_guard<std::mutex> lock(g_telemetry_mutex);
        g_mounted_root = resolved_root;
    }
    outlast::shims::kernel32::set_asset_root(resolved_root.c_str());
    LOGI("Asset root mounted: %s", resolved_root.c_str());
    inject_120hz_engine_ini(resolved_root);

    if (!outlast::init_virtual_memory()) {
        LOGW("init_virtual_memory failed");
        return -1;
    }

    outlast::shims::msvcr100::register_msvcr100_shims();
    outlast::shims::user32::register_user32_shims();
    outlast::shims::win32_misc::register_win32_misc_shims();
    outlast::shims::network::register_network_offline_shims();
    outlast::shims::media_audio::register_media_audio_shims();
    outlast::shims::graphics::register_graphics_vulkan_shims();
    if (outlast::register_all_lifted_functions != nullptr) {
        outlast::register_all_lifted_functions();
        LOGI("Registered lifted OLGame function table");
    }

    outlast::gfx::AdrenoConfig cfg{};
    cfg.width = (width > 0) ? width : 1920U;
    cfg.height = (height > 0) ? height : 1080U;
    cfg.target_refresh_hz = 120U;
    if (!outlast::gfx::AdrenoVulkanBackend::instance().initialize(window, cfg)) {
        LOGW("AdrenoVulkanBackend initialization deferred/failed");
    }

    g_window = window;
    g_fps_window_start = std::chrono::steady_clock::now();
    g_fps_window_frames = 0;
    g_frame_count.store(0, std::memory_order_relaxed);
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
    if (backend.is_initialized() && backend.has_swapchain() && backend.begin_frame(img_idx)) {
        (void)backend.present_frame(img_idx);
    }

    const uint64_t total = g_frame_count.fetch_add(1, std::memory_order_relaxed) + 1;
    ++g_fps_window_frames;
    const auto now = std::chrono::steady_clock::now();
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        now - g_fps_window_start).count();
    if (elapsed_ms >= 500) {
        const uint32_t fps = static_cast<uint32_t>(
            (g_fps_window_frames * 1000ULL) / static_cast<uint64_t>(elapsed_ms));
        g_fps.store(fps, std::memory_order_relaxed);
        g_fps_window_frames = 0;
        g_fps_window_start = now;
    }
    if (total == 1 || (total % 120ULL) == 0ULL) {
        LOGI("Game_TickFrame: frame=%llu, fps=%u, swapchain=%s",
             static_cast<unsigned long long>(total),
             g_fps.load(std::memory_order_relaxed),
             backend.has_swapchain() ? "active" : "none");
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
    LOGI("Game_Shutdown invoked");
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
Java_com_outlast_recomp_MainActivity_nativeOnSurfaceReady(
    JNIEnv* env, jobject thiz, jobject surface, jint width, jint height) {
    (void)thiz;
#ifdef __ANDROID__
    if (surface == nullptr) {
        return;
    }
    ANativeWindow* win = ANativeWindow_fromSurface(env, surface);
    if (win == nullptr) {
        return;
    }
    LOGI("nativeOnSurfaceReady: win=%p (%dx%d)", static_cast<void*>(win), width, height);
    if (g_window != nullptr && g_window != win) {
        ANativeWindow_release(g_window);
    }
    g_window = win;
    (void)outlast::gfx::AdrenoVulkanBackend::instance().attach_window(
        win, static_cast<uint32_t>(width), static_cast<uint32_t>(height));
#else
    (void)env;
    (void)surface;
    (void)width;
    (void)height;
#endif
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_outlast_recomp_MainActivity_nativeGetTelemetry(JNIEnv* env, jobject thiz) {
    (void)thiz;
    std::string root;
    std::string drv;
    {
        std::lock_guard<std::mutex> lock(g_telemetry_mutex);
        root = g_mounted_root;
        drv = g_active_driver;
    }
    const uint64_t frames = g_frame_count.load(std::memory_order_relaxed);
    const uint32_t fps = g_fps.load(std::memory_order_relaxed);
    char buf[256];
    std::snprintf(buf, sizeof(buf),
                  "Outlast Recomp • %u FPS | Frames: %llu | %s | %s",
                  fps, static_cast<unsigned long long>(frames),
                  drv.c_str(), root.c_str());
    return env->NewStringUTF(buf);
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
