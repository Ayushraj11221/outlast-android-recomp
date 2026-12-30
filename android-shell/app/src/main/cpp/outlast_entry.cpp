#include <malloc.h>
#include <csignal>
#include <fcntl.h>
#include <ucontext.h>
#include <unistd.h>
#include "game_entry.h"

#include "../../../../../runtime/cpu_context.h"
#include "../../../../../shims/dxvk_adreno_backend.h"
#include "../../../../../shims/shim_registry.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fstream>
#include <jni.h>
#include <mutex>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <thread>
#include <ucontext.h>
#include <vector>

#include <csetjmp>
#include <unwind.h>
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
namespace shims::graphics { void install_gfx_hooks(); }
}  // namespace outlast

namespace outlast::shims {
namespace kernel32 {
void set_asset_root(const char* root) noexcept;
void register_kernel32_shims();
}
namespace msvcr100 { void register_msvcr100_shims(); }
namespace user32 { void register_user32_shims(); }
namespace win32_misc { void register_win32_misc_shims(); }
namespace network { void register_network_offline_shims(); }
namespace media_audio { void register_media_audio_shims(); }
namespace graphics { void register_graphics_vulkan_shims(); }
namespace xinput {
void register_xinput_shims();
void register_haptics_jni_bridge(JNIEnv* env, jobject bridge_instance) noexcept;
void update_gamepad_state(uint16_t buttons, uint8_t lt, uint8_t rt,
                          int16_t lx, int16_t ly, int16_t rx, int16_t ry) noexcept;
}  // namespace xinput
}  // namespace outlast::shims

extern "C" const char* outlast_lifted_name(uint64_t a, char (*buf)[32]) noexcept;
extern "C" void outlast_dump_waits() noexcept;
extern "C" void outlast_sample_thread_pcs() noexcept;
extern "C" void outlast_profile_start(uint32_t seconds) noexcept;
extern "C" void outlast_profile_add_tid(int tid) noexcept;
extern "C" void outlast_dump_d3d_calls() noexcept;
extern "C" void outlast_dump_d3d_state_calls() noexcept;
extern "C" void outlast_dump_d3d_res_calls() noexcept;
extern "C" void outlast_dump_d3d_rec_calls() noexcept;
extern "C" void outlast_dump_thread_apis() noexcept;
extern "C" void outlast_dump_thread_stacks() noexcept;
extern "C" uint32_t outlast_current_tid() noexcept;

extern "C" uint64_t outlast_real_presents();

namespace {

std::atomic<bool> g_running{false};
std::atomic<uint64_t> g_frame_count{0};
std::atomic<uint32_t> g_fps{0};
void* g_vulkan_dl = nullptr;
ANativeWindow* g_window = nullptr;

std::mutex g_telemetry_mutex;
std::string g_mounted_root = "/sdcard/Download/Outlast";
std::string g_active_driver = "libvulkan.so";
std::string g_boot_milestone = "Init";
char g_last_milestone_cstr[128] = "Init";
char g_crash_hud[192] = "";
std::atomic<bool> g_has_crash{false};
std::atomic<bool> g_first_present_done{false};
std::thread g_game_thread;
std::atomic<outlast::CPUContext*> g_main_ctx{nullptr};
std::atomic<uint64_t> g_main_stack_base{0};
auto g_fps_window_start = std::chrono::steady_clock::now();
uint64_t g_fps_window_frames = 0;

void (*g_main_crash_handler)(int, siginfo_t*, void*) = nullptr;
thread_local bool g_in_prev_handler = false;

void crash_signal_handler(int sig, siginfo_t* info, void* uctx) {
    const uint64_t fault_addr = (info != nullptr)
                                    ? static_cast<uint64_t>(reinterpret_cast<uintptr_t>(info->si_addr))
                                    : 0ULL;
    uint64_t pc = 0;
#if defined(__ANDROID__) && defined(__aarch64__)
    if (uctx != nullptr) {
        auto* uc = reinterpret_cast<ucontext_t*>(uctx);
        pc = static_cast<uint64_t>(uc->uc_mcontext.pc);
        if (sig == SIGSEGV && fault_addr < 0x2000ULL && pc >= 0x1000ULL) {
            uint8_t* teb_ptr = (outlast::g_tls_teb_base != nullptr) ? outlast::g_tls_teb_base : outlast::g_teb_base;
            if (teb_ptr != nullptr) {
            const uint32_t insn = *reinterpret_cast<const uint32_t*>(static_cast<uintptr_t>(pc));
            const bool is_uimm = (insn & 0x3B000000u) == 0x39000000u;
            const bool is_reg  = (insn & 0x3B200C00u) == 0x38200800u;
            const bool is_unsc = (insn & 0x3B200C00u) == 0x38000000u;
            const bool is_idx  = (insn & 0x3B200400u) == 0x38000400u;
            if (is_uimm || is_reg || is_unsc || is_idx) {
                const uint32_t size = (insn >> 30) & 3u;
                const uint32_t opc  = (insn >> 22) & 3u;
                const uint32_t rn   = (insn >> 5) & 0x1Fu;
                const uint32_t rt   = insn & 0x1Fu;
                uint8_t* host_ptr   = teb_ptr + fault_addr;
                if (opc == 0u) {
                    const uint64_t val = (rt == 31u) ? 0ULL : uc->uc_mcontext.regs[rt];
                    if (size == 0u) { uint8_t v = static_cast<uint8_t>(val); std::memcpy(host_ptr, &v, 1); }
                    else if (size == 1u) { uint16_t v = static_cast<uint16_t>(val); std::memcpy(host_ptr, &v, 2); }
                    else if (size == 2u) { uint32_t v = static_cast<uint32_t>(val); std::memcpy(host_ptr, &v, 4); }
                    else { std::memcpy(host_ptr, &val, 8); }
                } else {
                    uint64_t out = 0;
                    if (size == 0u) {
                        uint8_t v = 0; std::memcpy(&v, host_ptr, 1);
                        if (opc == 2u) out = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int8_t>(v)));
                        else if (opc == 3u) out = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(v)));
                        else out = v;
                    } else if (size == 1u) {
                        uint16_t v = 0; std::memcpy(&v, host_ptr, 2);
                        if (opc == 2u) out = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int16_t>(v)));
                        else if (opc == 3u) out = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(v)));
                        else out = v;
                    } else if (size == 2u) {
                        uint32_t v = 0; std::memcpy(&v, host_ptr, 4);
                        if (opc == 2u) out = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(v)));
                        else out = v;
                    } else {
                        std::memcpy(&out, host_ptr, 8);
                    }
                    if (rt != 31u) uc->uc_mcontext.regs[rt] = out;
                }
                if (is_idx && rn != 31u) {
                    const int64_t simm9 = (static_cast<int32_t>(insn << 11)) >> 23;
                    uc->uc_mcontext.regs[rn] = static_cast<uint64_t>(static_cast<int64_t>(uc->uc_mcontext.regs[rn]) + simm9);
                }
                uc->uc_mcontext.pc += 4;
                return;
            }
            }
        }
    }
#else
    (void)uctx;
#endif
    if (g_in_prev_handler) {
        // Low-address emulation failed: let the main handler write the crash report.
        if (g_main_crash_handler != nullptr) g_main_crash_handler(sig, info, uctx);
        return;
    }
    std::snprintf(g_crash_hud, sizeof(g_crash_hud),
                  "CRASH sig=%d fault=0x%llx pc=0x%llx (%s)",
                  sig,
                  static_cast<unsigned long long>(fault_addr),
                  static_cast<unsigned long long>(pc),
                  g_last_milestone_cstr);
    g_has_crash.store(true, std::memory_order_release);
#ifdef __ANDROID__
    __android_log_print(ANDROID_LOG_ERROR, "OutlastNative", "%s", g_crash_hud);
#endif
    std::signal(sig, SIG_DFL);
    std::raise(sig);
}

void install_crash_handler() noexcept {
    struct sigaction sa{};
    sa.sa_sigaction = &crash_signal_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, nullptr);
    sigaction(SIGILL, &sa, nullptr);
}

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

namespace {
constexpr size_t kMaxIatStubs = 8192;
constexpr size_t kIatRingSize = 16;
char g_iat_names[kMaxIatStubs][96]{};
outlast::LiftedFunc g_iat_orig_fn[kMaxIatStubs]{};
std::atomic<uint8_t> g_iat_logged[kMaxIatStubs]{};
std::atomic<uint64_t> g_total_iat_calls{0};
std::atomic<uint32_t> g_iat_counts[kMaxIatStubs]{};  // per-API call counts for the heartbeat "what is it doing" report
uint32_t g_iat_counts_prev[kMaxIatStubs]{};
std::atomic<uint32_t> g_unique_iat_seq{0};
std::atomic<uint32_t> g_last_iat_idx{0xFFFFFFFFu};
std::atomic<uint32_t> g_iat_ring[kIatRingSize]{};
std::atomic<uint64_t> g_iat_ring_seq{0};

// Last API each guest thread called. One fixed slot per thread, found with a
// short probe and filled with a relaxed compare-exchange: no locks, no alloc.
constexpr size_t kThreadApiSlots = 64;
struct ThreadApiSlot {
    std::atomic<uint32_t> tid{0};  // 0 = free slot
    std::atomic<uint32_t> last_idx{0xFFFFFFFFu};
    std::atomic<uint64_t> calls{0};
    std::atomic<uint64_t> last_ms{0};
};
ThreadApiSlot g_thread_apis[kThreadApiSlots];

uint64_t now_ms() noexcept {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

// Returns the slot index that belongs to tid, or false when the table is full.
bool thread_api_slot(uint32_t tid, size_t& out) noexcept {
    const size_t start = static_cast<size_t>(tid) & (kThreadApiSlots - 1);
    for (size_t p = 0; p < kThreadApiSlots; ++p) {
        const size_t i = (start + p) & (kThreadApiSlots - 1);
        ThreadApiSlot& s = g_thread_apis[i];
        const uint32_t cur = s.tid.load(std::memory_order_relaxed);
        if (cur == tid) {
            out = i;
            return true;
        }
        if (cur == 0) {
            uint32_t expected = 0;
            if (s.tid.compare_exchange_strong(expected, tid, std::memory_order_acq_rel,
                                              std::memory_order_relaxed) ||
                expected == tid) {
                out = i;
                return true;
            }
        }
    }
    return false;
}

void note_thread_api(uint32_t tid, uint32_t idx) noexcept {
    if (tid == 0) return;
    size_t i = 0;
    if (!thread_api_slot(tid, i)) return;
    ThreadApiSlot& s = g_thread_apis[i];
    s.last_idx.store(idx, std::memory_order_relaxed);
    s.calls.fetch_add(1, std::memory_order_relaxed);
    s.last_ms.store(now_ms(), std::memory_order_relaxed);
}

std::mutex g_trace_file_mutex;
FILE* g_trace_file = nullptr;

char g_trace_file_path[512]{};
struct sigaction g_prev_sigsegv{};

void format_dl_symbol(uintptr_t addr, char* out, size_t out_sz) noexcept {
    if (addr == 0) {
        std::snprintf(out, out_sz, "0x0");
        return;
    }
    Dl_info dli{};
    if (::dladdr(reinterpret_cast<const void*>(addr), &dli) != 0) {
        if (dli.dli_sname != nullptr && dli.dli_saddr != nullptr) {
            const uintptr_t off = addr - reinterpret_cast<uintptr_t>(dli.dli_saddr);
            std::snprintf(out, out_sz, "%s+0x%llx", dli.dli_sname, static_cast<unsigned long long>(off));
            return;
        }
        if (dli.dli_fname != nullptr && dli.dli_fbase != nullptr) {
            const char* slash = std::strrchr(dli.dli_fname, '/');
            const char* base_name = (slash != nullptr) ? (slash + 1) : dli.dli_fname;
            const uintptr_t off = addr - reinterpret_cast<uintptr_t>(dli.dli_fbase);
            std::snprintf(out, out_sz, "%s+0x%llx", base_name, static_cast<unsigned long long>(off));
            return;
        }
    }
    std::snprintf(out, out_sz, "unknown");
}

struct BtState { uintptr_t pcs[32]; int n; };
_Unwind_Reason_Code bt_cb(struct _Unwind_Context* c, void* arg) {
    auto* st = static_cast<BtState*>(arg);
    const uintptr_t pc = _Unwind_GetIP(c);
    if (pc != 0 && st->n < 32) st->pcs[st->n++] = pc;
    return st->n >= 32 ? _URC_END_OF_STACK : _URC_NO_REASON;
}

void outlast_crash_signal_handler(int sig, siginfo_t* info, void* uctx) noexcept {
    const uintptr_t fault = (info != nullptr) ? reinterpret_cast<uintptr_t>(info->si_addr) : 0;
    if (sig == SIGSEGV && fault < 0x2000ULL &&
        (g_prev_sigsegv.sa_flags & SA_SIGINFO) != 0 &&
        g_prev_sigsegv.sa_sigaction != nullptr && !g_in_prev_handler) {
        g_in_prev_handler = true;
        g_prev_sigsegv.sa_sigaction(sig, info, uctx);
        g_in_prev_handler = false;
        return;
    }
    uintptr_t pc = 0;
    uintptr_t lr = 0;
    uint64_t x0 = 0, x1 = 0, x2 = 0, x3 = 0, x8 = 0;
#if defined(__aarch64__)
    if (uctx != nullptr) {
        const auto* uc = reinterpret_cast<const ucontext_t*>(uctx);
        pc = static_cast<uintptr_t>(uc->uc_mcontext.pc);
        lr = static_cast<uintptr_t>(uc->uc_mcontext.regs[30]);
        x0 = static_cast<uint64_t>(uc->uc_mcontext.regs[0]);
        x1 = static_cast<uint64_t>(uc->uc_mcontext.regs[1]);
        x2 = static_cast<uint64_t>(uc->uc_mcontext.regs[2]);
        x3 = static_cast<uint64_t>(uc->uc_mcontext.regs[3]);
        x8 = static_cast<uint64_t>(uc->uc_mcontext.regs[8]);
    }
#else
    (void)uctx;
#endif
    char pc_sym[160]{};
    char lr_sym[160]{};
    format_dl_symbol(pc, pc_sym, sizeof(pc_sym));
    format_dl_symbol(lr, lr_sym, sizeof(lr_sym));

    const uint32_t idx = g_last_iat_idx.load(std::memory_order_relaxed);
    const char* last_api = (idx < kMaxIatStubs) ? g_iat_names[idx] : "none";

    std::snprintf(g_crash_hud, sizeof(g_crash_hud),
                  "CRASH sig=%d fault=0x%llx pc=%s (%s)",
                  sig,
                  static_cast<unsigned long long>(fault),
                  pc_sym,
                  last_api);
    g_has_crash.store(true, std::memory_order_release);

    for (int pass = 0; pass < 2 && g_trace_file_path[0] != '\0'; ++pass) {
        char crash_path[sizeof(g_trace_file_path) + 16];
        const char* target = g_trace_file_path;
        int oflags = O_WRONLY | O_CREAT | O_APPEND;
        if (pass == 1) {
            // second copy in crash_last.txt (same folder), truncated, easy to find
            std::snprintf(crash_path, sizeof(crash_path), "%s", g_trace_file_path);
            char* slash = std::strrchr(crash_path, '/');
            if (slash == nullptr) break;
            std::snprintf(slash + 1, sizeof(crash_path) - static_cast<size_t>(slash + 1 - crash_path), "crash_last.txt");
            target = crash_path;
            oflags = O_WRONLY | O_CREAT | O_TRUNC;
        }
        const int fd = ::open(target, oflags, 0666);
        if (fd >= 0) {
            char msg[1024];
            const int n = std::snprintf(
                msg, sizeof(msg),
                "\n[CRASH] signal=%d fault_addr=0x%llx pc=0x%llx (%s) lr=0x%llx (%s) last_api=%s\n"
                "[CRASH_REGS] x0=0x%llx x1=0x%llx x2=0x%llx x3=0x%llx x8=0x%llx\n",
                sig,
                static_cast<unsigned long long>(fault),
                static_cast<unsigned long long>(pc), pc_sym,
                static_cast<unsigned long long>(lr), lr_sym,
                last_api,
                static_cast<unsigned long long>(x0),
                static_cast<unsigned long long>(x1),
                static_cast<unsigned long long>(x2),
                static_cast<unsigned long long>(x3),
                static_cast<unsigned long long>(x8));
            if (n > 0) {
                (void)::write(fd, msg, static_cast<size_t>(n));
            }
            const uint64_t total_ring = g_iat_ring_seq.load(std::memory_order_relaxed);
            const size_t count = static_cast<size_t>(std::min<uint64_t>(total_ring, kIatRingSize));
            const uint64_t start = total_ring - count;
            {
                BtState bt{};
                _Unwind_Backtrace(bt_cb, &bt);
                for (int i = 0; i < bt.n; ++i) {
                    char sym[160]{};
                    format_dl_symbol(bt.pcs[i], sym, sizeof(sym));
                    char lifted[32]{};
                    if (const char* name = outlast_lifted_name(bt.pcs[i], &lifted)) {
                        const size_t used = std::strlen(sym);
                        std::snprintf(sym + used, sizeof(sym) - used, " %s", name);
                    }
                    char bl[260];
                    const int bn = std::snprintf(bl, sizeof(bl), "[CRASH_BT] #%d 0x%llx %s\n", i,
                                                 static_cast<unsigned long long>(bt.pcs[i]), sym);
                    if (bn > 0) (void)::write(fd, bl, static_cast<size_t>(bn));
                }
            }
            char ring_hdr[] = "[CRASH_IAT_RING] recent calls (oldest -> newest):\n";
            (void)::write(fd, ring_hdr, sizeof(ring_hdr) - 1);
            for (size_t i = 0; i < count; ++i) {
                const uint32_t ridx = g_iat_ring[(start + i) & (kIatRingSize - 1)].load(std::memory_order_relaxed);
                const char* rname = (ridx < kMaxIatStubs) ? g_iat_names[ridx] : "none";
                char line[160];
                const int ln = std::snprintf(line, sizeof(line), "  [%zu] %s\n", i, rname);
                if (ln > 0) {
                    (void)::write(fd, line, static_cast<size_t>(ln));
                }
            }
            ::close(fd);
        }
    }
#ifdef __ANDROID__
    __android_log_print(ANDROID_LOG_ERROR, "OutlastNative",
                        "[CRASH] sig=%d fault=0x%llx pc=0x%llx (%s) lr=0x%llx (%s) last_api=%s",
                        sig,
                        static_cast<unsigned long long>(fault),
                        static_cast<unsigned long long>(pc), pc_sym,
                        static_cast<unsigned long long>(lr), lr_sym,
                        last_api);
#endif
    struct sigaction dfl{};
    dfl.sa_handler = SIG_DFL;
    ::sigaction(sig, &dfl, nullptr);
    ::raise(sig);
}

void install_crash_trace_handler(const std::string& trace_path) noexcept {
    std::snprintf(g_trace_file_path, sizeof(g_trace_file_path), "%s", trace_path.c_str());
    struct sigaction sa{};
    g_main_crash_handler = &outlast_crash_signal_handler;
    sa.sa_sigaction = &outlast_crash_signal_handler;
    sa.sa_flags = SA_SIGINFO;
    ::sigemptyset(&sa.sa_mask);
    ::sigaction(SIGSEGV, &sa, &g_prev_sigsegv);
    ::sigaction(SIGILL, &sa, nullptr);
    ::sigaction(SIGBUS, &sa, nullptr);
    ::sigaction(SIGABRT, &sa, nullptr);
    ::sigaction(SIGSYS, &sa, nullptr);
    ::sigaction(SIGFPE, &sa, nullptr);
}

void open_iat_trace_file(const std::string& root_dir) noexcept {
    install_crash_trace_handler(root_dir + "/iat_trace.log");
    std::lock_guard<std::mutex> lock(g_trace_file_mutex);
    if (g_trace_file != nullptr) {
        std::fclose(g_trace_file);
        g_trace_file = nullptr;
    }
    const std::string trace_path = root_dir + "/iat_trace.log";
    (void)std::rename(trace_path.c_str(), (root_dir + "/iat_trace_prev.log").c_str());
    g_trace_file = std::fopen(trace_path.c_str(), "a");  // append: raw crash-handler writes must not be overwritten
    if (g_trace_file != nullptr) {
        std::fprintf(g_trace_file, "=== Outlast ARM64 Recomp IAT Execution Trace ===\n");
        std::fflush(g_trace_file);
    }
}

void write_iat_trace_line(const char* line) noexcept {
    std::lock_guard<std::mutex> lock(g_trace_file_mutex);
    if (g_trace_file != nullptr) {
        std::fputs(line, g_trace_file);
        std::fputc('\n', g_trace_file);
        std::fflush(g_trace_file);
    }
}
}  // namespace

extern "C" void outlast_write_iat_trace_line(const char* line) noexcept {
    if (line != nullptr) {
        write_iat_trace_line(line);
    }
}

// One line per guest thread that called at least one shimmed API.
extern "C" void outlast_dump_thread_apis() noexcept {
    const uint64_t now = now_ms();
    for (size_t i = 0; i < kThreadApiSlots; ++i) {
        const ThreadApiSlot& s = g_thread_apis[i];
        const uint32_t tid = s.tid.load(std::memory_order_relaxed);
        if (tid == 0) continue;
        const uint32_t idx = s.last_idx.load(std::memory_order_relaxed);
        const char* api = (idx < kMaxIatStubs) ? g_iat_names[idx] : "none";
        const uint64_t calls = s.calls.load(std::memory_order_relaxed);
        const uint64_t last = s.last_ms.load(std::memory_order_relaxed);
        const uint64_t idle = (now > last) ? (now - last) : 0;
        char buf[224];
        std::snprintf(buf, sizeof(buf), "[THREADAPI] tid=%u last_api=%s calls=%llu idle_ms=%llu",
                      tid, api, static_cast<unsigned long long>(calls),
                      static_cast<unsigned long long>(idle));
        write_iat_trace_line(buf);
    }
}

extern "C" void outlast_report_dispatch_miss(uint64_t target_va, uint64_t ret_va,
                                             uint64_t rcx_va, uint64_t rdx_va) {
    // Group misses by (target, from) so one broken vtable slot costs one line, not thousands.
    struct MissPair {
        uint64_t target;
        uint64_t from;
        uint32_t count;
    };
    static constexpr int kMaxPairs = 100;
    static MissPair pairs[kMaxPairs];
    static std::atomic<int> unique_pairs{0};
    static std::mutex miss_mutex;

    uint32_t count = 0;
    {
        std::lock_guard<std::mutex> lock(miss_mutex);
        int idx = -1;
        const int n = unique_pairs.load(std::memory_order_relaxed);
        for (int i = 0; i < n; ++i) {
            if (pairs[i].target == target_va && pairs[i].from == ret_va) {
                idx = i;
                break;
            }
        }
        if (idx < 0) {
            if (n >= kMaxPairs) {
                return;
            }
            idx = n;
            pairs[idx] = MissPair{target_va, ret_va, 0};
            unique_pairs.store(n + 1, std::memory_order_relaxed);
        }
        count = ++pairs[idx].count;
    }

    if ((count & (count - 1)) != 0) {  // print on 1, 2, 4, 8, ... occurrences only
        return;
    }
    char line[176];
    std::snprintf(line, sizeof(line),
                  "[MISSED CALL] target=0x%llx from=0x%llx rcx=0x%llx rdx=0x%llx x%u",
                  static_cast<unsigned long long>(target_va), static_cast<unsigned long long>(ret_va),
                  static_cast<unsigned long long>(rcx_va), static_cast<unsigned long long>(rdx_va),
                  count);
    write_iat_trace_line(line);
    if (ret_va == 0x1400f7e14ULL && count <= 4) {  // GC object loop: show the bad object's bytes
        const uint64_t* q = reinterpret_cast<const uint64_t*>(static_cast<uintptr_t>(rcx_va));
        char l2[240];
        std::snprintf(l2, sizeof(l2),
                      "[BADOBJ] obj=0x%llx +0:%llx +8:%llx +10:%llx +18:%llx +20:%llx +28:%llx +30:%llx +38:%llx usable=%zu",
                      static_cast<unsigned long long>(rcx_va),
                      (unsigned long long)q[0], (unsigned long long)q[1], (unsigned long long)q[2],
                      (unsigned long long)q[3], (unsigned long long)q[4], (unsigned long long)q[5],
                      (unsigned long long)q[6], (unsigned long long)q[7],
                      ::malloc_usable_size(reinterpret_cast<void*>(static_cast<uintptr_t>(rcx_va))));
        write_iat_trace_line(l2);
    }
}

// Per-call bookkeeping (shared atomics, clock reads) costs a lot when many threads call
// Win32 APIs thousands of times per frame, so it only runs when /sdcard/Outlast/diag.txt exists.
static bool iat_diag() noexcept {
    static const bool on = (access("/sdcard/Outlast/diag.txt", F_OK) == 0);
    return on;
}

static thread_local uint32_t t_last_api = 0xFFFFFFFFu;  // per-thread, no sharing: read by the profiler's signal handler
extern "C" const char* outlast_tls_api_name() noexcept {
    return (t_last_api < kMaxIatStubs) ? g_iat_names[t_last_api] : "none";
}

extern "C" void outlast_trace_iat(outlast::CPUContext* c, uint64_t stub_idx) noexcept {
    t_last_api = static_cast<uint32_t>(stub_idx);
    const bool diag = iat_diag();
    if (diag) g_total_iat_calls.fetch_add(1, std::memory_order_relaxed);
    outlast::LiftedFunc orig = nullptr;
    if (stub_idx < kMaxIatStubs) {
        if (diag) {
            g_last_iat_idx.store(static_cast<uint32_t>(stub_idx), std::memory_order_relaxed);
            note_thread_api(outlast_current_tid(), static_cast<uint32_t>(stub_idx));
            g_iat_counts[stub_idx].fetch_add(1, std::memory_order_relaxed);
            const uint64_t rseq = g_iat_ring_seq.fetch_add(1, std::memory_order_relaxed);
            g_iat_ring[rseq & (kIatRingSize - 1)].store(static_cast<uint32_t>(stub_idx), std::memory_order_relaxed);
        }
        orig = g_iat_orig_fn[stub_idx];
        uint8_t expected = 0;
        if (g_iat_logged[stub_idx].compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
            const uint32_t seq = g_unique_iat_seq.fetch_add(1, std::memory_order_relaxed) + 1;
            const uint64_t rcx = (c != nullptr) ? c->rcx : 0ULL;
            const uint64_t rdx = (c != nullptr) ? c->rdx : 0ULL;
            char buf[256];
            std::snprintf(buf, sizeof(buf), "[%s] #%u %s (rcx=0x%llx, rdx=0x%llx)",
                          (orig != nullptr) ? "DOES - SHIMMED" : "MISSING - UNSHIMMED",
                          seq,
                          g_iat_names[stub_idx],
                          static_cast<unsigned long long>(rcx),
                          static_cast<unsigned long long>(rdx));
            LOGI("%s", buf);
            write_iat_trace_line(buf);
        }
    }
    if (orig != nullptr) {
        orig(c);
    } else if (c != nullptr) {
        c->rax = 0;
    }
    if (c != nullptr) {
        c->rsp += 8;
    }
}

bool map_pe_image_and_tls(const std::string& asset_root,
                          uint64_t stack_base,
                          uint64_t stack_limit,
                          uint64_t& out_entry_va,
                          uint64_t& out_gs_base,
                          std::vector<uint8_t>& out_tls_block) noexcept {
    out_entry_va = 0;
    out_gs_base = 0;

    const std::string candidates[] = {
        asset_root + "/Binaries/Win64/OLGame.exe",
        asset_root + "/OLGame.exe"
    };
    std::ifstream pe_file;
    std::string loaded_path;
    for (const auto& path : candidates) {
        pe_file.open(path, std::ios::binary);
        if (pe_file.good()) {
            loaded_path = path;
            break;
        }
        pe_file.clear();
    }
    if (!pe_file.good()) {
        LOGW("OLGame.exe not found under %s; cannot map PE sections", asset_root.c_str());
        return false;
    }

    uint8_t dos_hdr[64]{};
    pe_file.read(reinterpret_cast<char*>(dos_hdr), sizeof(dos_hdr));
    if (!pe_file.good() || dos_hdr[0] != 'M' || dos_hdr[1] != 'Z') {
        LOGW("Invalid DOS header in %s", loaded_path.c_str());
        return false;
    }
    uint32_t e_lfanew = 0;
    std::memcpy(&e_lfanew, dos_hdr + 0x3C, sizeof(e_lfanew));

    pe_file.seekg(static_cast<std::streamoff>(e_lfanew), std::ios::beg);
    uint8_t nt_hdr[264]{};
    pe_file.read(reinterpret_cast<char*>(nt_hdr), sizeof(nt_hdr));
    if (!pe_file.good() || std::memcmp(nt_hdr, "PE\0\0", 4) != 0) {
        LOGW("Invalid PE signature in %s", loaded_path.c_str());
        return false;
    }

    uint16_t num_sections = 0;
    uint16_t opt_hdr_size = 0;
    std::memcpy(&num_sections, nt_hdr + 6, sizeof(num_sections));
    std::memcpy(&opt_hdr_size, nt_hdr + 20, sizeof(opt_hdr_size));

    // PE32+ Optional Header starts at nt_hdr + 24
    uint32_t entry_rva = 0;
    uint32_t size_of_headers = 0;
    uint32_t import_dir_rva = 0;
    uint32_t tls_dir_rva = 0;
    std::memcpy(&entry_rva, nt_hdr + 24 + 16, sizeof(entry_rva));
    std::memcpy(&size_of_headers, nt_hdr + 24 + 60, sizeof(size_of_headers));
    if (opt_hdr_size >= 128) {
        std::memcpy(&import_dir_rva, nt_hdr + 24 + 112 + 1 * 8, sizeof(import_dir_rva));
    }
    if (opt_hdr_size >= 192) {
        std::memcpy(&tls_dir_rva, nt_hdr + 24 + 112 + 9 * 8, sizeof(tls_dir_rva));
    }

    if (outlast::g_mem_base != nullptr && size_of_headers <= outlast::g_mem_span) {
        pe_file.seekg(0, std::ios::beg);
        pe_file.read(reinterpret_cast<char*>(outlast::g_mem_base), size_of_headers);
    }

    const std::streamoff sec_table_off = static_cast<std::streamoff>(e_lfanew) + 24 + opt_hdr_size;
    pe_file.seekg(sec_table_off, std::ios::beg);
    struct PeSectionHeader {
        char name[8];
        uint32_t virtual_size;
        uint32_t virtual_address;
        uint32_t size_of_raw_data;
        uint32_t pointer_to_raw_data;
        uint8_t rest[16];
    };
    std::vector<PeSectionHeader> sections(num_sections);
    pe_file.read(reinterpret_cast<char*>(sections.data()),
                 static_cast<std::streamsize>(num_sections * sizeof(PeSectionHeader)));

    for (const auto& sec : sections) {
        if (sec.virtual_address >= outlast::g_mem_span) {
            continue;
        }
        const size_t avail = outlast::g_mem_span - sec.virtual_address;
        const size_t raw_cap = (sec.virtual_size > 0)
                                   ? std::min<size_t>(sec.size_of_raw_data, sec.virtual_size)
                                   : static_cast<size_t>(sec.size_of_raw_data);
        const size_t max_copy = std::min<size_t>(raw_cap, avail);
        if (max_copy > 0 && sec.pointer_to_raw_data > 0) {
            pe_file.seekg(static_cast<std::streamoff>(sec.pointer_to_raw_data), std::ios::beg);
            pe_file.read(reinterpret_cast<char*>(outlast::g_mem_base + sec.virtual_address),
                         static_cast<std::streamsize>(max_copy));
        }
        if (sec.virtual_size > max_copy) {
            const size_t zero_len = std::min<size_t>(sec.virtual_size - max_copy, avail - max_copy);
            if (zero_len > 0) {
                std::memset(outlast::g_mem_base + sec.virtual_address + max_copy, 0, zero_len);
            }
        }
    }

    out_entry_va = outlast::OL_IMAGE_BASE + entry_rva;

    // Allocate real guest .data buffers inside g_mem_base (0x144000000+) for MSVC CRT data imports.
    size_t guest_data_cursor = 0x04000000ULL;
    auto alloc_guest_data = [&](size_t bytes) noexcept -> uint64_t {
        const size_t aligned = (bytes + 15ULL) & ~15ULL;
        if (guest_data_cursor + aligned > outlast::g_mem_span) {
            return 0ULL;
        }
        const uint64_t va = outlast::OL_IMAGE_BASE + guest_data_cursor;
        std::memset(outlast::g_mem_base + guest_data_cursor, 0, aligned);
        guest_data_cursor += aligned;
        return va;
    };

    static const char kGuestCmdLineA[] = "OLGame.exe -nosound -nomovies";
    static const char16_t kGuestCmdLineW[] = u"OLGame.exe -nosound -nomovies";
    const uint64_t cmd_a_str_va = alloc_guest_data(sizeof(kGuestCmdLineA));
    if (cmd_a_str_va != 0) {
        std::memcpy(outlast::mem_translate(cmd_a_str_va), kGuestCmdLineA, sizeof(kGuestCmdLineA));
    }
    const uint64_t cmd_w_str_va = alloc_guest_data(sizeof(kGuestCmdLineW));
    if (cmd_w_str_va != 0) {
        std::memcpy(outlast::mem_translate(cmd_w_str_va), kGuestCmdLineW, sizeof(kGuestCmdLineW));
    }
    const uint64_t acmdln_va = alloc_guest_data(sizeof(uint64_t));
    if (acmdln_va != 0) outlast::mem_write<uint64_t>(acmdln_va, cmd_a_str_va);
    const uint64_t wcmdln_va = alloc_guest_data(sizeof(uint64_t));
    if (wcmdln_va != 0) outlast::mem_write<uint64_t>(wcmdln_va, cmd_w_str_va);
    const uint64_t commode_va = alloc_guest_data(sizeof(int32_t));
    const uint64_t fmode_va = alloc_guest_data(sizeof(int32_t));
    const uint64_t empty_env_a_va = alloc_guest_data(sizeof(uint64_t));
    const uint64_t environ_va = alloc_guest_data(sizeof(uint64_t));
    if (environ_va != 0) outlast::mem_write<uint64_t>(environ_va, empty_env_a_va);
    const uint64_t initenv_va = alloc_guest_data(sizeof(uint64_t));
    if (initenv_va != 0) outlast::mem_write<uint64_t>(initenv_va, empty_env_a_va);
    const uint64_t empty_env_w_va = alloc_guest_data(sizeof(uint64_t));
    const uint64_t wenviron_va = alloc_guest_data(sizeof(uint64_t));
    if (wenviron_va != 0) outlast::mem_write<uint64_t>(wenviron_va, empty_env_w_va);
    const uint64_t winitenv_va = alloc_guest_data(sizeof(uint64_t));
    if (winitenv_va != 0) outlast::mem_write<uint64_t>(winitenv_va, empty_env_w_va);
    const uint64_t mb_cur_max_va = alloc_guest_data(sizeof(int32_t));
    if (mb_cur_max_va != 0) outlast::mem_write<int32_t>(mb_cur_max_va, 1);

    const uint64_t ctype_table_va = alloc_guest_data(257 * sizeof(uint16_t));
    if (ctype_table_va != 0) {
        auto* tbl = reinterpret_cast<uint16_t*>(outlast::mem_translate(ctype_table_va));
        for (int ch = 0; ch < 256; ++ch) {
            uint16_t mask = 0;
            if (ch >= 'A' && ch <= 'Z') mask |= 0x0001u | 0x0100u;
            if (ch >= 'a' && ch <= 'z') mask |= 0x0002u | 0x0100u;
            if (ch >= '0' && ch <= '9') mask |= 0x0004u | 0x0080u;
            if (ch == ' ' || (ch >= '\t' && ch <= '\r')) mask |= 0x0008u;
            if (ch == ' ' || ch == '\t') mask |= 0x0040u;
            if ((ch >= 'A' && ch <= 'F') || (ch >= 'a' && ch <= 'f')) mask |= 0x0080u;
            if (ch < 0x20 || ch == 0x7F) mask |= 0x0020u;
            if (ch >= 0x21 && ch <= 0x7E && (mask & (0x0001u | 0x0002u | 0x0004u)) == 0) mask |= 0x0010u;
            tbl[ch + 1] = mask;
        }
    }
    const uint64_t ctype_base_va = (ctype_table_va != 0) ? (ctype_table_va + sizeof(uint16_t)) : 0ULL;
    const uint64_t pctype_va = alloc_guest_data(sizeof(uint64_t));
    if (pctype_va != 0) outlast::mem_write<uint64_t>(pctype_va, ctype_base_va);
    const uint64_t pwctype_va = alloc_guest_data(sizeof(uint64_t));
    if (pwctype_va != 0) outlast::mem_write<uint64_t>(pwctype_va, ctype_base_va);

    auto resolve_data_import_va = [&](const std::string& sym) noexcept -> uint64_t {
        if (sym == "_acmdln") return acmdln_va;
        if (sym == "_wcmdln") return wcmdln_va;
        if (sym == "_commode") return commode_va;
        if (sym == "_fmode") return fmode_va;
        if (sym == "_environ") return environ_va;
        if (sym == "_wenviron") return wenviron_va;
        if (sym == "__initenv") return initenv_va;
        if (sym == "__winitenv") return winitenv_va;
        if (sym == "_pctype") return pctype_va;
        if (sym == "_pwctype") return pwctype_va;
        if (sym == "__mb_cur_max") return mb_cur_max_va;
        return 0ULL;
    };

    // Patch PE Import Address Table (IAT) so indirect calls & data imports resolve to shims
    if (import_dir_rva != 0 && import_dir_rva < outlast::g_mem_span) {
        void* iat_mem = ::mmap(nullptr, kMaxIatStubs * 32, PROT_READ | PROT_WRITE | PROT_EXEC,
                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (iat_mem != MAP_FAILED) {
            auto* iat_base = static_cast<uint8_t*>(iat_mem);
            size_t stub_idx = 0;
            size_t shimmed_count = 0;
            size_t unshimmed_count = 0;
            size_t data_import_count = 0;

            struct PeImportDesc {
                uint32_t orig_first_thunk;
                uint32_t time_date_stamp;
                uint32_t forwarder_chain;
                uint32_t name_rva;
                uint32_t first_thunk;
            };
            for (size_t desc_off = import_dir_rva;
                 desc_off + sizeof(PeImportDesc) <= outlast::g_mem_span;
                 desc_off += sizeof(PeImportDesc)) {
                PeImportDesc desc{};
                std::memcpy(&desc, outlast::g_mem_base + desc_off, sizeof(desc));
                if (desc.name_rva == 0 && desc.first_thunk == 0) {
                    break;
                }
                if (desc.name_rva >= outlast::g_mem_span || desc.first_thunk >= outlast::g_mem_span) {
                    continue;
                }
                const char* raw_dll = reinterpret_cast<const char*>(outlast::g_mem_base + desc.name_rva);
                std::string dll_upper(raw_dll);
                for (char& ch : dll_upper) {
                    if (ch >= 'a' && ch <= 'z') {
                        ch = static_cast<char>(ch - 'a' + 'A');
                    }
                }
                const uint32_t lookup_rva = (desc.orig_first_thunk != 0) ? desc.orig_first_thunk : desc.first_thunk;
                for (size_t slot = 0; stub_idx < kMaxIatStubs; ++slot) {
                    const size_t l_off = lookup_rva + slot * 8;
                    const size_t i_off = desc.first_thunk + slot * 8;
                    if (l_off + 8 > outlast::g_mem_span || i_off + 8 > outlast::g_mem_span) {
                        break;
                    }
                    uint64_t thunk = 0;
                    std::memcpy(&thunk, outlast::g_mem_base + l_off, sizeof(thunk));
                    if (thunk == 0) {
                        break;
                    }
                    std::string sym_name;
                    if ((thunk & (1ULL << 63)) != 0) {
                        sym_name = "Ordinal_" + std::to_string(thunk & 0xFFFFULL);
                    } else {
                        const uint64_t hint_rva = thunk & 0x7FFFFFFFULL;
                        if (hint_rva + 2 < outlast::g_mem_span) {
                            sym_name = reinterpret_cast<const char*>(outlast::g_mem_base + hint_rva + 2);
                        }
                    }
                    const uint64_t data_va = resolve_data_import_va(sym_name);
                    if (data_va != 0ULL) {
                        std::memcpy(outlast::g_mem_base + i_off, &data_va, sizeof(data_va));
                        ++data_import_count;
                        continue;
                    }
                    outlast::LiftedFunc fn = outlast::shims::lookup_shim(dll_upper.c_str(), sym_name.c_str());
                    uint8_t* slot_ptr = iat_base + stub_idx * 32;
                    if (stub_idx < kMaxIatStubs) {
                        snprintf(g_iat_names[stub_idx], sizeof(g_iat_names[stub_idx]),
                                 "%s!%s", dll_upper.c_str(), sym_name.c_str());
                    }
                    if (stub_idx < kMaxIatStubs) {
                        g_iat_orig_fn[stub_idx] = fn;
                    }
                    if (fn != nullptr) {
                        ++shimmed_count;
                    } else {
                        ++unshimmed_count;
                    }
#if defined(__aarch64__)
                    // 32-byte slot: movz x1, #stub_idx; ldr x16, #12; br x16; nop; .quad target
                    auto* code = reinterpret_cast<uint32_t*>(slot_ptr);
                    code[0] = 0xD2800001u | ((static_cast<uint32_t>(stub_idx) & 0xFFFFu) << 5);
                    code[1] = 0x58000070u;
                    code[2] = 0xD61F0200u;
                    code[3] = 0xD503201Fu;
                    const uint64_t target_fn = reinterpret_cast<uint64_t>(&outlast_trace_iat);
                    std::memcpy(slot_ptr + 16, &target_fn, sizeof(target_fn));
                    __builtin___clear_cache(reinterpret_cast<char*>(slot_ptr),
                                            reinterpret_cast<char*>(slot_ptr + 24));
                    fn = reinterpret_cast<outlast::LiftedFunc>(slot_ptr);
#else
                    if (fn == nullptr) {
                        fn = +[](outlast::CPUContext* c) noexcept { outlast_trace_iat(c, kMaxIatStubs); };
                    }
#endif
                    const uint64_t stub_va = reinterpret_cast<uint64_t>(slot_ptr);
                    outlast::register_lifted_func(stub_va, fn);
                    std::memcpy(outlast::g_mem_base + i_off, &stub_va, sizeof(stub_va));
                    ++stub_idx;
                }
            }
            LOGI("Patched PE IAT: %zu shimmed, %zu unshimmed, %zu data imports",
                 shimmed_count, unshimmed_count, data_import_count);
        }
    }

    // Set up page-aligned Win64 TEB (2 pages = 8192B for TlsSlots at +0x1480), PEB, ProcessParameters, and TLS array
    auto alloc_pages = [](size_t bytes) noexcept -> uint8_t* {
        void* p = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        return (p != MAP_FAILED) ? static_cast<uint8_t*>(p) : nullptr;
    };
    uint8_t* teb = alloc_pages(8192);
    uint8_t* peb = alloc_pages(4096);
    uint8_t* proc_params = alloc_pages(4096);
    uint8_t* tls_slots = alloc_pages(4096);
    if (teb == nullptr || peb == nullptr || proc_params == nullptr || tls_slots == nullptr) {
        LOGW("Failed to mmap Win64 TEB/PEB/TLS pages");
        return false;
    }

    const uint64_t teb_va = reinterpret_cast<uint64_t>(teb);
    const uint64_t peb_va = reinterpret_cast<uint64_t>(peb);
    const uint64_t params_va = reinterpret_cast<uint64_t>(proc_params);
    const uint64_t tls_slots_va = reinterpret_cast<uint64_t>(tls_slots);
    out_gs_base = teb_va;

    if (tls_dir_rva != 0 && tls_dir_rva + 40 <= outlast::g_mem_span) {
        const uint8_t* tls_dir = outlast::g_mem_base + tls_dir_rva;
        uint64_t start_va = 0;
        uint64_t end_va = 0;
        uint64_t index_va = 0;
        std::memcpy(&start_va, tls_dir + 0, sizeof(start_va));
        std::memcpy(&end_va, tls_dir + 8, sizeof(end_va));
        std::memcpy(&index_va, tls_dir + 16, sizeof(index_va));
        const size_t tls_size = (end_va > start_va) ? static_cast<size_t>(end_va - start_va) : 256;
        out_tls_block.assign(tls_size + 64, 0);
        if (end_va > start_va) {
            std::memcpy(out_tls_block.data(), outlast::mem_translate(start_va), tls_size);
        }
        if (index_va != 0) {
            outlast::mem_write<uint32_t>(index_va, 0);
        }
    } else {
        out_tls_block.assign(4096, 0);
    }
    const uint64_t tls0_va = reinterpret_cast<uint64_t>(out_tls_block.data());
    std::memcpy(tls_slots, &tls0_va, sizeof(tls0_va));

    // Populate Win64 TEB
    const uint64_t pid = 1000ULL;
    const uint64_t tid = 1001ULL;
    std::memcpy(teb + 0x08, &stack_base, sizeof(stack_base));
    std::memcpy(teb + 0x10, &stack_limit, sizeof(stack_limit));
    std::memcpy(teb + 0x30, &teb_va, sizeof(teb_va));       // NtCurrentTeb() Self
    std::memcpy(teb + 0x40, &pid, sizeof(pid));             // ClientId.UniqueProcess
    std::memcpy(teb + 0x48, &tid, sizeof(tid));             // ClientId.UniqueThread
    std::memcpy(teb + 0x58, &tls_slots_va, sizeof(tls_slots_va));  // ThreadLocalStoragePointer (64-slot array)
    std::memcpy(teb + 0x60, &peb_va, sizeof(peb_va));       // ProcessEnvironmentBlock

    // Populate Win64 PEB
    const uint64_t img_base = outlast::OL_IMAGE_BASE;
    std::memcpy(peb + 0x10, &img_base, sizeof(img_base));   // ImageBaseAddress
    std::memcpy(peb + 0x20, &params_va, sizeof(params_va)); // ProcessParameters

    LOGI("Mapped PE %s: sections=%u, entry=0x%llx, teb=0x%llx, peb=0x%llx",
         loaded_path.c_str(), num_sections,
         static_cast<unsigned long long>(out_entry_va),
         static_cast<unsigned long long>(teb_va),
         static_cast<unsigned long long>(peb_va));
    return true;
}

}  // namespace

extern "C" void outlast_report_boot_milestone(const char* milestone) {
    if (milestone == nullptr) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(g_telemetry_mutex);
        g_boot_milestone = milestone;
        std::snprintf(g_last_milestone_cstr, sizeof(g_last_milestone_cstr), "%s", milestone);
    }
    if (std::strstr(milestone, "Present") != nullptr) {
        g_first_present_done.store(true, std::memory_order_release);
    }
    LOGI("UE3 Boot Milestone: %s", milestone);
}namespace outlast_assert_guard {

static thread_local sigjmp_buf g_probe_jmp;
static thread_local volatile sig_atomic_t g_probe_active = 0;

static void probe_fault_handler(int sig, siginfo_t* info, void* uctx) {
    (void)sig;
    (void)info;
    (void)uctx;
    if (g_probe_active) {
        g_probe_active = 0;
        siglongjmp(g_probe_jmp, 1);
    }
    _exit(128 + sig);
}

template <typename T>
static bool safe_guest_read(uint64_t addr, T* out) {
    if (addr < 0x10000ULL || !out) {
        return false;
    }
    struct sigaction sa{}, old_segv{}, old_bus{};
    sa.sa_sigaction = probe_fault_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigaction(SIGSEGV, &sa, &old_segv);
    sigaction(SIGBUS, &sa, &old_bus);

    bool ok = false;
    g_probe_active = 1;
    if (sigsetjmp(g_probe_jmp, 1) == 0) {
        *out = outlast::mem_read<T>(addr);
        ok = true;
    }
    g_probe_active = 0;

    sigaction(SIGSEGV, &old_segv, nullptr);
    sigaction(SIGBUS, &old_bus, nullptr);
    return ok;
}

static std::string read_guest_utf16_preview(uint64_t guest_ptr, size_t max_chars = 160) {
    uint16_t first_ch = 0;
    if (!safe_guest_read<uint16_t>(guest_ptr, &first_ch)) {
        return "<unmapped>";
    }
    std::string out;
    out.reserve(max_chars);
    for (size_t i = 0; i < max_chars; ++i) {
        uint16_t ch = 0;
        if (!safe_guest_read<uint16_t>(guest_ptr + i * sizeof(uint16_t), &ch)) {
            out += "<trunc>";
            break;
        }
        if (ch == 0) break;
        if (ch < 0x80) {
            if (ch == '\n') out += "\\n";
            else if (ch == '\r') out += "\\r";
            else if (ch == '"') out += "'";
            else out.push_back(static_cast<char>(ch));
        } else if (ch < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (ch >> 6)));
            out.push_back(static_cast<char>(0x80 | (ch & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xE0 | (ch >> 12)));
            out.push_back(static_cast<char>(0x80 | ((ch >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (ch & 0x3F)));
        }
    }
    return out;
}

} // namespace outlast_assert_guard

// Linkage and signature must match the declaration emitted by pe_lifter.py.
void outlast_trace_assert_state(const outlast::CPUContext* ctx, uint64_t site_va) {
    if (!ctx) return;

    // Name-table probes fire once per name, so only log the first few.
    if (site_va != 0x1400a9650ULL) {
        static int probes = 0;
        if (probes++ >= 40) return;
        char line[256];
        std::snprintf(line, sizeof(line), "[PROBE] 0x%llx rax=0x%llx rbx=0x%llx rcx=0x%llx rdi=0x%llx r12=0x%llx",
                      static_cast<unsigned long long>(site_va), static_cast<unsigned long long>(ctx->rax),
                      static_cast<unsigned long long>(ctx->rbx), static_cast<unsigned long long>(ctx->rcx),
                      static_cast<unsigned long long>(ctx->rdi), static_cast<unsigned long long>(ctx->r12));
        write_iat_trace_line(line);
    }

    uint32_t rbx_plus_8 = 0;
    const bool rbx_valid = outlast_assert_guard::safe_guest_read<uint32_t>(ctx->rbx + 8ULL, &rbx_plus_8);

    uint32_t names_array_num = 0;
    constexpr uint64_t kNamesArrayNumVA = 0x141ff8fa8ULL;
    const bool names_valid = outlast_assert_guard::safe_guest_read<uint32_t>(kNamesArrayNumVA, &names_array_num);

    uint64_t ret_addr = 0;
    outlast_assert_guard::safe_guest_read<uint64_t>(ctx->rsp, &ret_addr);

    const std::string expr_str = outlast_assert_guard::read_guest_utf16_preview(ctx->rcx);
    const std::string file_str = outlast_assert_guard::read_guest_utf16_preview(ctx->rdx);
    const std::string fmt_str  = outlast_assert_guard::read_guest_utf16_preview(ctx->r9);
    const uint32_t    line_num = static_cast<uint32_t>(ctx->r8 & 0xFFFFFFFFULL);

    char buf[1024];
    std::snprintf(
        buf, sizeof(buf),
        "[ASSERT_TRACE] site=0x%llx ret=0x%llx rbx=0x%llx [rbx+8]=%u(valid=%d) "
        "Names.ArrayNum=%u(valid=%d) rcx=0x%llx(\"%s\") rdx=0x%llx(\"%s\") line=%u fmt=\"%s\"",
        static_cast<unsigned long long>(site_va),
        static_cast<unsigned long long>(ret_addr),
        static_cast<unsigned long long>(ctx->rbx),
        rbx_plus_8,
        rbx_valid ? 1 : 0,
        names_array_num,
        names_valid ? 1 : 0,
        static_cast<unsigned long long>(ctx->rcx), expr_str.c_str(),
        static_cast<unsigned long long>(ctx->rdx), file_str.c_str(),
        line_num,
        fmt_str.c_str()
    );

    write_iat_trace_line(buf);

    if (site_va != 0x1400a9650ULL) return;

    // First UE3 assert: print it, print the guest call chain, then stop.
    std::snprintf(buf, sizeof(buf), "[ASSERT] %.300s | %.300s:%u",
                  reinterpret_cast<const char*>(outlast::mem_translate(ctx->rcx)),
                  reinterpret_cast<const char*>(outlast::mem_translate(ctx->rdx)),
                  line_num);
    write_iat_trace_line(buf);

    const uint64_t stack_base = outlast::mem_read<uint64_t>(0x8ULL);  // TEB StackBase
    int frames = 0;
    for (uint64_t sp = ctx->rsp; sp + 8 <= stack_base && frames < 48; sp += 8) {
        const uint64_t va = outlast::mem_read<uint64_t>(sp);
        if (va < 0x140001010ULL || va >= 0x141460000ULL) continue;
        const uint8_t* ip = outlast::mem_translate(va);
        // Keep only values that directly follow a call instruction.
        const bool after_call = ip[-5] == 0xE8 || (ip[-6] == 0xFF && ip[-5] == 0x15) ||
                                (ip[-2] == 0xFF && (ip[-1] & 0xF8) == 0xD0) ||
                                (ip[-3] == 0xFF && (ip[-2] & 0xF8) == 0x50) ||
                                (ip[-6] == 0xFF && (ip[-5] & 0xF8) == 0x90);
        if (!after_call) continue;
        std::snprintf(buf, sizeof(buf), "[STACK] #%d 0x%llx", frames++,
                      static_cast<unsigned long long>(va));
        write_iat_trace_line(buf);
    }
    std::abort();
}

extern "C" int32_t Game_Init(ANativeWindow* window,
                             const char* asset_root,
                             const char* vulkan_driver_path,
                             uint32_t width,
                             uint32_t height) {
    if (g_running.load(std::memory_order_acquire)) {
        return 0;
    }
    if (g_game_thread.joinable()) {
        // A previous session's game thread is still alive (the app was reopened after its surface
        // went away). Assigning a new std::thread over a joinable one calls std::terminate, and the
        // recompiled game cannot be started twice in one process. Exit so the next launch is clean.
        LOGW("Game_Init: previous game thread still alive, exiting process for a clean restart");
        write_iat_trace_line("[BOOT] re-init refused: previous game thread alive, exiting process");
        _exit(0);
    }

    LOGI("Game_Init starting (%ux%u, window=%p)", width, height, static_cast<void*>(window));
    install_crash_handler();
    preload_vulkan_driver(vulkan_driver_path);

    const std::string resolved_root = detect_asset_root(asset_root);
    {
        std::lock_guard<std::mutex> lock(g_telemetry_mutex);
        g_mounted_root = resolved_root;
    }
    outlast::shims::kernel32::set_asset_root(resolved_root.c_str());
    open_iat_trace_file(resolved_root);
    LOGI("Asset root mounted: %s", resolved_root.c_str());
    inject_120hz_engine_ini(resolved_root);

    if (!outlast::init_virtual_memory()) {
        LOGW("init_virtual_memory failed");
        return -1;
    }

    outlast::shims::kernel32::register_kernel32_shims();
    outlast::shims::msvcr100::register_msvcr100_shims();
    outlast::shims::user32::register_user32_shims();
    outlast::shims::win32_misc::register_win32_misc_shims();
    outlast::shims::network::register_network_offline_shims();
    outlast::shims::media_audio::register_media_audio_shims();
    outlast::shims::graphics::register_graphics_vulkan_shims();
    outlast::shims::xinput::register_xinput_shims();
    if (outlast::register_all_lifted_functions != nullptr) {
        outlast::register_all_lifted_functions();
        outlast::shims::graphics::install_gfx_hooks();
        {
            char name[32];
            (void)outlast_lifted_name(0, &name);  // build the crash log's name table now
        }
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
    g_first_present_done.store(false, std::memory_order_relaxed);
    g_running.store(true, std::memory_order_release);

    g_game_thread = std::thread([resolved_root]() {
        outlast_profile_add_tid(static_cast<int>(::gettid()));
        outlast_profile_start(600);  // profile: hottest functions every 20 s for 600 s
        constexpr size_t kGuestStackBytes = 8ULL * 1024ULL * 1024ULL;
        const long raw_page = sysconf(_SC_PAGESIZE);
        const size_t guard_bytes = (raw_page > 0) ? static_cast<size_t>(raw_page) : 4096ULL;
        const size_t total_map_bytes = guard_bytes + kGuestStackBytes;
        void* raw_map = mmap(nullptr, total_map_bytes, PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (raw_map == MAP_FAILED) {
            LOGW("Failed to mmap 8 MiB guest stack");
            outlast_report_boot_milestone("Guest stack mmap failed");
            return;
        }
        mprotect(raw_map, guard_bytes, PROT_NONE);
        struct StackUnmapper {
            void* ptr;
            size_t len;
            ~StackUnmapper() {
                if (ptr != nullptr && ptr != MAP_FAILED) {
                    munmap(ptr, len);
                }
            }
        } stack_guard{raw_map, total_map_bytes};

        uint8_t* stack_mem = static_cast<uint8_t*>(raw_map) + guard_bytes;
        const uint64_t stack_limit = reinterpret_cast<uint64_t>(stack_mem);
        const uint64_t stack_base = reinterpret_cast<uint64_t>(stack_mem + kGuestStackBytes);
        LOGI("Allocated 8 MiB guest stack [0x%llx..0x%llx) with %zuB bottom guard page",
             static_cast<unsigned long long>(stack_limit),
             static_cast<unsigned long long>(stack_base),
             guard_bytes);

        uint64_t entry_va = 0;
        uint64_t gs_base = 0;
        std::vector<uint8_t> tls_block;
        if (!map_pe_image_and_tls(resolved_root, stack_base, stack_limit,
                                  entry_va, gs_base, tls_block)) {
            outlast_report_boot_milestone("PE map failed (OLGame.exe missing)");
            return;
        }

        static const char kCmdLine[] = "OLGame.exe -nosound -nomovies";
        outlast::g_teb_base = reinterpret_cast<uint8_t*>(gs_base);
        outlast::g_tls_teb_base = reinterpret_cast<uint8_t*>(gs_base);
        outlast::CPUContext ctx{};
        ctx.rsp = (stack_base - 64) & ~0xFULL;
        ctx.rsp -= 8;  // Win64 ABI return address slot (popped by WinMain's ret)
        outlast::mem_write<uint64_t>(ctx.rsp, 0ULL);
        ctx.gs_base = gs_base;
        ctx.rcx = outlast::OL_IMAGE_BASE;
        ctx.rdx = 0;
        ctx.r8 = reinterpret_cast<uint64_t>(kCmdLine);
        ctx.r9 = 10;  // SW_SHOWDEFAULT

        g_main_stack_base.store(stack_base, std::memory_order_release);
        g_main_ctx.store(&ctx, std::memory_order_release);
        outlast_report_boot_milestone("WinMain entered");
        write_iat_trace_line("[MILESTONE] WinMain entered");
        const bool ok = outlast::g_func_table.dispatch(entry_va, &ctx);
        write_iat_trace_line("[MILESTONE] WinMain exited");
        LOGI("Lifted WinMain exited (dispatched=%d, rax=0x%llx)",
             ok ? 1 : 0, static_cast<unsigned long long>(ctx.rax));
    });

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
    if (!g_first_present_done.load(std::memory_order_acquire) && !backend.external_presenting() &&
        backend.is_initialized() && backend.has_swapchain() && backend.begin_frame(img_idx)) {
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
        const uint32_t last_idx = g_last_iat_idx.load(std::memory_order_relaxed);
        const char* last_api = (last_idx < kMaxIatStubs) ? g_iat_names[last_idx] : "none";
        const uint64_t calls = g_total_iat_calls.load(std::memory_order_relaxed);
        LOGI("Game_TickFrame: frame=%llu, fps=%u, iat_calls=%llu, last_api=%s",
             static_cast<unsigned long long>(total),
             g_fps.load(std::memory_order_relaxed),
             static_cast<unsigned long long>(calls),
             last_api);
        unsigned long long rss_mb = 0;
        if (FILE* sm = std::fopen("/proc/self/statm", "r")) {
            unsigned long long pages_total = 0, pages_rss = 0;
            if (std::fscanf(sm, "%llu %llu", &pages_total, &pages_rss) == 2) rss_mb = (pages_rss * 4096ULL) >> 20;
            std::fclose(sm);
        }
        char hb_buf[240];
        std::snprintf(hb_buf, sizeof(hb_buf), "[HEARTBEAT] frame=%llu total_iat_calls=%llu rss_mb=%llu fps=%u last_api=%s",
                      static_cast<unsigned long long>(total),
                      static_cast<unsigned long long>(calls),
                      rss_mb, g_fps.load(std::memory_order_relaxed),
                      last_api);
        write_iat_trace_line(hb_buf);
        {   // every 20th heartbeat: how many D3D9 device calls the game made (state layer + stubs)
            static int s_d3d_dump = 0;
            if ((++s_d3d_dump % 20) == 1) {
                outlast_dump_d3d_calls();
                outlast_dump_d3d_state_calls();
                outlast_dump_d3d_res_calls();
                outlast_dump_d3d_rec_calls();
            }
        }

        // Stall detector: if no IAT call happened for several heartbeats, dump where the
        // main guest thread is (register state and guest return addresses on its stack).
        {
            static uint64_t s_prev_calls = 0;
            static int s_same = 0;
            s_same = (!iat_diag() || calls != s_prev_calls) ? 0 : s_same + 1;
            s_prev_calls = calls;
            if (s_same == 3 || s_same == 30) {
                outlast::CPUContext* mc = g_main_ctx.load(std::memory_order_acquire);
                const uint64_t sb = g_main_stack_base.load(std::memory_order_acquire);
                if (mc != nullptr && sb != 0) {
                    char l[300];
                    std::snprintf(l, sizeof(l), "[STALL] rsp=0x%llx rbp=0x%llx rax=0x%llx rcx=0x%llx rdx=0x%llx rbx=0x%llx rsi=0x%llx rdi=0x%llx r8=0x%llx r9=0x%llx",
                                  (unsigned long long)mc->rsp, (unsigned long long)mc->rbp, (unsigned long long)mc->rax,
                                  (unsigned long long)mc->rcx, (unsigned long long)mc->rdx, (unsigned long long)mc->rbx,
                                  (unsigned long long)mc->rsi, (unsigned long long)mc->rdi, (unsigned long long)mc->r8, (unsigned long long)mc->r9);
                    write_iat_trace_line(l);
                    outlast_dump_waits();
                    outlast_dump_thread_apis();
                    outlast_dump_thread_stacks();
                    outlast_sample_thread_pcs();
                    outlast_dump_d3d_calls();
                    outlast_dump_d3d_state_calls();
                    outlast_dump_d3d_res_calls();
                    outlast_dump_d3d_rec_calls();
                    const uint64_t rsp = mc->rsp;
                    if (rsp != 0 && rsp < sb && (sb - rsp) < (8ULL << 20)) {
                        std::string bt = "[STALL_STACK]";
                        int found = 0;
                        for (uint64_t a = rsp; a + 8 <= sb && a < rsp + 16384 && found < 40; a += 8) {
                            uint64_t v;
                            std::memcpy(&v, reinterpret_cast<const void*>(a), 8);
                            if (v >= 0x140000000ULL && v < 0x142100000ULL) {
                                char t[40];
                                std::snprintf(t, sizeof(t), " +%llx:%llx", (unsigned long long)(a - rsp), (unsigned long long)v);
                                bt += t;
                                ++found;
                            }
                        }
                        write_iat_trace_line(bt.c_str());
                    }
                }
            }
        }

        // Top 5 APIs called since the last heartbeat: shows what the game is busy doing.
        uint32_t top_idx[5] = {0, 0, 0, 0, 0};
        uint32_t top_val[5] = {0, 0, 0, 0, 0};
        for (size_t i = 0; i < kMaxIatStubs; ++i) {
            const uint32_t cur = g_iat_counts[i].load(std::memory_order_relaxed);
            const uint32_t delta = cur - g_iat_counts_prev[i];
            g_iat_counts_prev[i] = cur;
            for (int k = 0; k < 5; ++k) {
                if (delta > top_val[k]) {
                    for (int m = 4; m > k; --m) { top_val[m] = top_val[m - 1]; top_idx[m] = top_idx[m - 1]; }
                    top_val[k] = delta;
                    top_idx[k] = static_cast<uint32_t>(i);
                    break;
                }
            }
        }
        char top_buf[500];
        int n = std::snprintf(top_buf, sizeof(top_buf), "[BUSY] top APIs since last heartbeat:");
        for (int k = 0; k < 5 && top_val[k] > 0 && n > 0 && n < 400; ++k) {
            n += std::snprintf(top_buf + n, sizeof(top_buf) - static_cast<size_t>(n), " %s=%u", g_iat_names[top_idx[k]], top_val[k]);
        }
        write_iat_trace_line(top_buf);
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
    if (g_game_thread.joinable()) {
        g_game_thread.join();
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
    std::string milestone;
    {
        std::lock_guard<std::mutex> lock(g_telemetry_mutex);
        root = g_mounted_root;
        drv = g_active_driver;
        milestone = g_boot_milestone;
    }
    const uint64_t frames = outlast_real_presents();
    static uint64_t last_f = 0;
    static auto last_t = std::chrono::steady_clock::now();
    static uint32_t shown_fps = 0;
    {
        const auto nowt = std::chrono::steady_clock::now();
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(nowt - last_t).count();
        if (ms >= 1000) {
            shown_fps = static_cast<uint32_t>(((frames - last_f) * 1000ULL) / static_cast<uint64_t>(ms));
            last_f = frames;
            last_t = nowt;
        }
    }
    const uint32_t fps = shown_fps;
    if (g_has_crash.load(std::memory_order_acquire)) {
        return env->NewStringUTF(g_crash_hud);
    }
    char buf[320];
    std::snprintf(buf, sizeof(buf),
                  "Outlast Recomp • %u FPS | Frames: %llu | %s | %s | Boot: %s",
                  fps, static_cast<unsigned long long>(frames),
                  drv.c_str(), root.c_str(), milestone.c_str());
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
