#include <sys/syscall.h>
#include <ucontext.h>
#include <signal.h>
#include "../runtime/cpu_context.h"
#include "../runtime/guest_exception.h"
#include "shim_registry.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <thread>
#include <fcntl.h>
#include <malloc.h>
#include <mutex>
#include <sched.h>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

#ifdef __ANDROID__
#include <android/log.h>
#endif

namespace outlast::shims::kernel32 {

namespace {

constexpr uint64_t kInvalidHandleValue = 0xFFFFFFFFFFFFFFFFULL;
constexpr uint32_t kGenericRead = 0x80000000U;
constexpr uint32_t kFileBegin = 0;
constexpr uint32_t kFileCurrent = 1;
constexpr uint32_t kFileEnd = 2;
constexpr uint64_t kQpcFrequencyHz = 1000000000ULL;  // 1 GHz (nanosecond clock_gettime)
constexpr const char* kAndroidAssetRoot = "/sdcard/Download/Outlast/";
inline std::string g_dynamic_asset_root = kAndroidAssetRoot;

// Snapdragon 7s Gen 3 default tier masks (overridden if dynamic topology detects fewer/different cores)
constexpr uint64_t kMaskOsAudioIo = 0x03ULL;       // Efficiency cores 0-1
constexpr uint64_t kMaskUe3Workers = 0x0CULL;      // Efficiency/mid cores 2-3
constexpr uint64_t kMaskGameRenderBig = 0xF0ULL;   // Cortex-A720 big cores 4-7

struct CpuTopology {
    int num_cpus = 8;
    uint64_t os_audio_mask = kMaskOsAudioIo;
    uint64_t worker_mask = kMaskUe3Workers;
    uint64_t big_core_mask = kMaskGameRenderBig;
    bool initialized = false;
};

CpuTopology g_topology;
std::once_flag g_topo_once;

void detect_cpu_topology() noexcept {
    long ncpu = ::sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu <= 0) {
        ncpu = 8;
    }
    g_topology.num_cpus = static_cast<int>(std::min<long>(ncpu, 16));

    std::array<uint64_t, 16> max_freq{};
    uint64_t min_f = UINT64_MAX;
    uint64_t max_f = 0;

    for (int cpu = 0; cpu < g_topology.num_cpus; ++cpu) {
        char path[96];
        std::snprintf(path, sizeof(path),
                      "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", cpu);
        FILE* f = std::fopen(path, "r");
        if (f != nullptr) {
            unsigned long long freq = 0;
            if (std::fscanf(f, "%llu", &freq) == 1 && freq > 0) {
                max_freq[cpu] = static_cast<uint64_t>(freq);
                min_f = std::min(min_f, max_freq[cpu]);
                max_f = std::max(max_f, max_freq[cpu]);
            }
            std::fclose(f);
        }
    }

    if (max_f > min_f && min_f != UINT64_MAX) {
        uint64_t big_mask = 0;
        uint64_t little_mask = 0;
        const uint64_t threshold = min_f + (max_f - min_f) / 2;
        for (int cpu = 0; cpu < g_topology.num_cpus; ++cpu) {
            if (max_freq[cpu] >= threshold) {
                big_mask |= (1ULL << cpu);
            } else {
                little_mask |= (1ULL << cpu);
            }
        }
        if (big_mask != 0) {
            g_topology.big_core_mask = big_mask;
        }
        if (little_mask != 0) {
            // Split little/mid cores between OS/audio/background I/O and UE3 workers
            uint64_t os_mask = little_mask & kMaskOsAudioIo;
            uint64_t wk_mask = little_mask & ~os_mask;
            g_topology.os_audio_mask = os_mask ? os_mask : little_mask;
            g_topology.worker_mask = wk_mask ? wk_mask : little_mask;
        }
    } else if (g_topology.num_cpus == 6) {
        // 6-core fallback topology: 0-1 OS/audio, 2-3 workers, 4-5 big cores
        g_topology.os_audio_mask = 0x03ULL;
        g_topology.worker_mask = 0x0CULL;
        g_topology.big_core_mask = 0x30ULL;
    }

    g_topology.initialized = true;
}

const CpuTopology& get_topology() noexcept {
    std::call_once(g_topo_once, detect_cpu_topology);
    return g_topology;
}

// Android ADPF (APerformanceHintManager) dynamic hooks via libandroid.so (API 31+)
struct APerformanceHintManager;
struct APerformanceHintSession;

using PfnGetManager = APerformanceHintManager* (*)();
using PfnCreateSession = APerformanceHintSession* (*)(
    APerformanceHintManager*, const int32_t*, size_t, int64_t);
using PfnReportActual = int (*)(APerformanceHintSession*, int64_t);
using PfnUpdateTarget = int (*)(APerformanceHintSession*, int64_t);
using PfnCloseSession = void (*)(APerformanceHintSession*);

struct AdpfState {
    void* libandroid = nullptr;
    PfnGetManager get_manager = nullptr;
    PfnCreateSession create_session = nullptr;
    PfnReportActual report_actual = nullptr;
    PfnUpdateTarget update_target = nullptr;
    PfnCloseSession close_session = nullptr;
    APerformanceHintManager* manager = nullptr;
    APerformanceHintSession* session = nullptr;
    std::mutex mutex;
};

AdpfState g_adpf;

void ensure_adpf_loaded() noexcept {
    if (g_adpf.libandroid != nullptr) {
        return;
    }
    g_adpf.libandroid = ::dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
    if (g_adpf.libandroid == nullptr) {
        return;
    }
    g_adpf.get_manager = reinterpret_cast<PfnGetManager>(
        ::dlsym(g_adpf.libandroid, "APerformanceHint_getManager"));
    g_adpf.create_session = reinterpret_cast<PfnCreateSession>(
        ::dlsym(g_adpf.libandroid, "APerformanceHint_createSession"));
    g_adpf.report_actual = reinterpret_cast<PfnReportActual>(
        ::dlsym(g_adpf.libandroid, "APerformanceHint_reportActualWorkDuration"));
    g_adpf.update_target = reinterpret_cast<PfnUpdateTarget>(
        ::dlsym(g_adpf.libandroid, "APerformanceHint_updateTargetWorkDuration"));
    g_adpf.close_session = reinterpret_cast<PfnCloseSession>(
        ::dlsym(g_adpf.libandroid, "APerformanceHint_closeSession"));

    if (g_adpf.get_manager != nullptr) {
        g_adpf.manager = g_adpf.get_manager();
    }
}

struct MappedFileHandle {
    int fd = -1;
    const uint8_t* mapped = nullptr;
    size_t size = 0;
    size_t offset = 0;
    bool writable = false;
    std::string path;
    int reads = 0;
};

std::mutex g_handle_mutex;
std::unordered_map<uint64_t, MappedFileHandle> g_handles;
uint64_t g_next_handle = 0x1000ULL;
thread_local uint32_t g_last_error = 0;

thread_local std::string g_last_raw_path;

std::string utf16_to_posix_path(uint64_t wstr_va) {
    if (wstr_va == 0) {
        return {};
    }
    std::string raw;
    for (size_t i = 0; i < 1024; ++i) {
        uint16_t ch = mem_read<uint16_t>(wstr_va + i * 2);
        if (ch == 0) {
            break;
        }
        raw.push_back(ch == '\\' ? '/' : static_cast<char>(ch & 0x7F));
    }

    g_last_raw_path = raw;
    if (raw.size() >= 2 && raw[1] == ':') {
        raw = raw.substr(2);
    }
    while (raw.rfind("../", 0) == 0) {
        raw = raw.substr(3);
    }
    while (!raw.empty() && raw[0] == '/') {
        raw.erase(raw.begin());
    }
    {   // collapse "." and ".." segments (e.g. Config/../../Engine/...)
        std::vector<std::string> segs;
        size_t pos = 0;
        while (pos <= raw.size()) {
            size_t nx = raw.find('/', pos);
            if (nx == std::string::npos) nx = raw.size();
            std::string seg = raw.substr(pos, nx - pos);
            if (seg == "..") { if (!segs.empty()) segs.pop_back(); }
            else if (!seg.empty() && seg != ".") segs.push_back(seg);
            pos = nx + 1;
        }
        std::string joined;
        for (size_t k = 0; k < segs.size(); ++k) { if (k) joined += '/'; joined += segs[k]; }
        const bool trailing = !raw.empty() && raw.back() == '/';
        raw = joined + (trailing && !joined.empty() ? "/" : "");
    }
    if (raw.size() >= 8 &&
        (raw[0] == 'O' || raw[0] == 'o') && (raw[1] == 'u' || raw[1] == 'U') &&
        (raw[2] == 't' || raw[2] == 'T') && (raw[3] == 'l' || raw[3] == 'L') &&
        (raw[4] == 'a' || raw[4] == 'A') && (raw[5] == 's' || raw[5] == 'S') &&
        (raw[6] == 't' || raw[6] == 'T') && raw[7] == '/') {
        raw = raw.substr(8);
    }

    return g_dynamic_asset_root + raw;
}

}  // namespace

enum class ThreadRole : uint8_t {
    OsAudioBackground = 0,
    Ue3LightWorker = 1,
    GameRenderBigCore = 2,
};

bool adpf_init_session(int64_t target_duration_ns, const int32_t* thread_ids, size_t count) noexcept {
    std::lock_guard<std::mutex> lock(g_adpf.mutex);
    ensure_adpf_loaded();
    if (g_adpf.manager == nullptr || g_adpf.create_session == nullptr ||
        thread_ids == nullptr || count == 0) {
        return false;
    }
    if (g_adpf.session != nullptr && g_adpf.close_session != nullptr) {
        g_adpf.close_session(g_adpf.session);
        g_adpf.session = nullptr;
    }
    g_adpf.session = g_adpf.create_session(g_adpf.manager, thread_ids, count, target_duration_ns);
    return g_adpf.session != nullptr;
}

void adpf_report_actual_work_duration(int64_t actual_ns) noexcept {
    std::lock_guard<std::mutex> lock(g_adpf.mutex);
    if (g_adpf.session != nullptr && g_adpf.report_actual != nullptr) {
        g_adpf.report_actual(g_adpf.session, actual_ns);
    }
}

void adpf_update_target_work_duration(int64_t target_ns) noexcept {
    std::lock_guard<std::mutex> lock(g_adpf.mutex);
    if (g_adpf.session != nullptr && g_adpf.update_target != nullptr) {
        g_adpf.update_target(g_adpf.session, target_ns);
    }
}

void adpf_shutdown_session() noexcept {
    std::lock_guard<std::mutex> lock(g_adpf.mutex);
    if (g_adpf.session != nullptr && g_adpf.close_session != nullptr) {
        g_adpf.close_session(g_adpf.session);
        g_adpf.session = nullptr;
    }
}

uint64_t apply_thread_role_affinity(ThreadRole role) noexcept {
    const CpuTopology& topo = get_topology();
    uint64_t mask = topo.big_core_mask;
    if (role == ThreadRole::OsAudioBackground) {
        mask = topo.os_audio_mask;
    } else if (role == ThreadRole::Ue3LightWorker) {
        mask = topo.worker_mask;
    }

    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    for (int cpu = 0; cpu < topo.num_cpus; ++cpu) {
        if ((mask & (1ULL << cpu)) != 0) {
            CPU_SET(cpu, &cpuset);
        }
    }
    ::sched_setaffinity(0, sizeof(cpuset), &cpuset);
    return mask;
}

// ---- Real synchronisation objects (see STUBS.md; replaces the old instant-return fakes) ----
thread_local uint32_t t_tid = 1001;  // main thread id; CreateThread sets its own

// Lets the diagnostic layer (outlast_entry.cpp) name the calling guest thread.
extern "C" uint32_t outlast_current_tid() noexcept { return t_tid; }

struct SyncObj {
    enum Kind { Event, Mutex, Semaphore, Thread } kind = Event;
    bool manual = false;
    bool signaled = false;
    int32_t count = 0;
    uint32_t owner = 0;
    uint32_t recursion = 0;
};

std::mutex g_sync_mu;
std::condition_variable g_sync_cv;
std::unordered_map<uint64_t, SyncObj> g_sync;
std::atomic<uint64_t> g_next_sync{0x6000};

uint64_t sync_create(const SyncObj& o) {
    std::lock_guard<std::mutex> lk(g_sync_mu);
    const uint64_t id = g_next_sync.fetch_add(1, std::memory_order_relaxed);
    g_sync.emplace(id, o);
    return id;
}

bool sync_can_acquire(const SyncObj& o, uint32_t tid) {
    switch (o.kind) {
        case SyncObj::Event: return o.signaled;
        case SyncObj::Mutex: return o.owner == 0 || o.owner == tid;
        case SyncObj::Semaphore: return o.count > 0;
        case SyncObj::Thread: return o.signaled;
    }
    return true;
}

void sync_do_acquire(SyncObj& o, uint32_t tid) {
    switch (o.kind) {
        case SyncObj::Event: if (!o.manual) o.signaled = false; break;
        case SyncObj::Mutex: o.owner = tid; ++o.recursion; break;
        case SyncObj::Semaphore: --o.count; break;
        case SyncObj::Thread: break;
    }
}

// Returns WAIT_OBJECT_0 + index, or 0x102 (WAIT_TIMEOUT). Unknown handles count as signalled.
uint32_t sync_wait(const uint64_t* hs, uint32_t n, bool all, uint32_t ms) {
    std::unique_lock<std::mutex> lk(g_sync_mu);
    const uint32_t tid = t_tid;
    const bool infinite = (ms == 0xFFFFFFFFU);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(infinite ? 0 : ms);
    for (;;) {
        int hit = -1;
        if (all) {
            bool ok = true;
            for (uint32_t i = 0; i < n && ok; ++i) {
                auto it = g_sync.find(hs[i]);
                if (it != g_sync.end() && !sync_can_acquire(it->second, tid)) ok = false;
            }
            if (ok) {
                for (uint32_t i = 0; i < n; ++i) {
                    auto it = g_sync.find(hs[i]);
                    if (it != g_sync.end()) sync_do_acquire(it->second, tid);
                }
                hit = 0;
            }
        } else {
            for (uint32_t i = 0; i < n && hit < 0; ++i) {
                auto it = g_sync.find(hs[i]);
                if (it == g_sync.end()) {
                    hit = static_cast<int>(i);
                } else if (sync_can_acquire(it->second, tid)) {
                    sync_do_acquire(it->second, tid);
                    hit = static_cast<int>(i);
                }
            }
        }
        if (hit >= 0) return static_cast<uint32_t>(hit);
        if (ms == 0) return 0x102U;
        if (infinite) {
            g_sync_cv.wait(lk);
        } else if (g_sync_cv.wait_until(lk, deadline) == std::cv_status::timeout) {
            return 0x102U;
        }
    }
}

void sync_set_signaled(uint64_t h, bool v) {
    std::lock_guard<std::mutex> lk(g_sync_mu);
    auto it = g_sync.find(h);
    if (it != g_sync.end()) it->second.signaled = v;
    g_sync_cv.notify_all();
}

// CRITICAL_SECTION lives in guest memory: RecursionCount at +12, OwningThread at +16.
std::mutex g_cs_mu;
std::condition_variable g_cs_cv;

uint32_t cs_rec_get(uint8_t* p) { uint32_t v; std::memcpy(&v, p + 12, 4); return v; }
void cs_rec_set(uint8_t* p, uint32_t v) { std::memcpy(p + 12, &v, 4); }
uint64_t cs_owner_get(uint8_t* p) { uint64_t v; std::memcpy(&v, p + 16, 8); return v; }
void cs_owner_set(uint8_t* p, uint64_t v) { std::memcpy(p + 16, &v, 8); }

void InitializeCriticalSection(CPUContext* ctx) noexcept {
    if (ctx->rcx == 0) return;
    std::lock_guard<std::mutex> lk(g_cs_mu);
    std::memset(mem_translate(ctx->rcx), 0, 40);
}

void InitializeCriticalSectionAndSpinCount(CPUContext* ctx) noexcept {
    InitializeCriticalSection(ctx);
    ctx->rax = 1;
}

void EnterCriticalSection(CPUContext* ctx) noexcept {
    if (ctx->rcx == 0) return;
    uint8_t* p = mem_translate(ctx->rcx);
    const uint64_t me = t_tid;
    std::unique_lock<std::mutex> lk(g_cs_mu);
    while (cs_owner_get(p) != 0 && cs_owner_get(p) != me) g_cs_cv.wait(lk);
    cs_owner_set(p, me);
    cs_rec_set(p, cs_rec_get(p) + 1);
}

void TryEnterCriticalSection(CPUContext* ctx) noexcept {
    if (ctx->rcx == 0) { ctx->rax = 0; return; }
    uint8_t* p = mem_translate(ctx->rcx);
    const uint64_t me = t_tid;
    std::lock_guard<std::mutex> lk(g_cs_mu);
    if (cs_owner_get(p) != 0 && cs_owner_get(p) != me) { ctx->rax = 0; return; }
    cs_owner_set(p, me);
    cs_rec_set(p, cs_rec_get(p) + 1);
    ctx->rax = 1;
}

void LeaveCriticalSection(CPUContext* ctx) noexcept {
    if (ctx->rcx == 0) return;
    uint8_t* p = mem_translate(ctx->rcx);
    std::lock_guard<std::mutex> lk(g_cs_mu);
    const uint32_t rec = cs_rec_get(p);
    if (rec > 1) {
        cs_rec_set(p, rec - 1);
        return;
    }
    cs_rec_set(p, 0);
    cs_owner_set(p, 0);
    g_cs_cv.notify_all();
}

static void trace_sync_create(const char* what, uint64_t handle, CPUContext* ctx, const char* extra) {
    static std::atomic<int> n{0};
    if (n.fetch_add(1, std::memory_order_relaxed) >= 3000) return;
    const uint64_t ret = (ctx->rsp != 0) ? mem_read<uint64_t>(ctx->rsp) : 0;
    char msg[200];
    std::snprintf(msg, sizeof(msg), "%s h=0x%llx tid=%llu ret=0x%llx %s", what, (unsigned long long)handle,
                  (unsigned long long)t_tid, (unsigned long long)ret, extra);
    trace_shim_msg("SYNC", msg);
}

void CreateEvent_(CPUContext* ctx) noexcept {  // (attrs, manualReset, initialState, name)
    SyncObj o;
    o.kind = SyncObj::Event;
    o.manual = (ctx->rdx & 0xFF) != 0;
    o.signaled = (ctx->r8 & 0xFF) != 0;
    ctx->rax = sync_create(o);
    if (ctx->rax >= 0x7600) {
        // Handles above 0x7600 include the main-thread stall event: log every one
        // of them, without the 3000-entry cap that trace_sync_create uses.
        const uint64_t ret = (ctx->rsp != 0) ? mem_read<uint64_t>(ctx->rsp) : 0;
        char msg[200];
        std::snprintf(msg, sizeof(msg), "h=0x%llx tid=%llu ret=0x%llx %s%s",
                      (unsigned long long)ctx->rax, (unsigned long long)t_tid,
                      (unsigned long long)ret, (o.signaled ? "signaled" : "unsignaled"),
                      (o.manual ? " manual" : " auto"));
        trace_shim_msg("CreateEvent", msg);
    } else {
        trace_sync_create("Event", ctx->rax, ctx, o.signaled ? "signaled" : "unsignaled");
    }
}

// Logs the first 3 SetEvent calls per handle, with its own counter and cap, so the
// shared trace_first_time cap (already used up by file traces) cannot hide them.
static void trace_set_event(uint64_t h, CPUContext* ctx) {
    static std::mutex mu;
    static std::unordered_map<uint64_t, uint32_t> per_handle;
    static std::atomic<uint32_t> total{0};
    uint32_t n = 0;
    {
        std::lock_guard<std::mutex> lk(mu);
        if (total.load(std::memory_order_relaxed) >= 4000) return;
        auto it = per_handle.find(h);
        if (it == per_handle.end()) {
            if (per_handle.size() >= 4000) return;
            it = per_handle.emplace(h, 0).first;
        }
        if (it->second >= 3) return;
        n = ++it->second;
        total.fetch_add(1, std::memory_order_relaxed);
    }
    const uint64_t ret = (ctx->rsp != 0) ? mem_read<uint64_t>(ctx->rsp) : 0;
    char msg[200];
    std::snprintf(msg, sizeof(msg), "h=0x%llx tid=%llu ret=0x%llx n=%u",
                  (unsigned long long)h, (unsigned long long)t_tid,
                  (unsigned long long)ret, n);
    trace_shim_msg("SETEVENT", msg);
}

void SetEvent(CPUContext* ctx) noexcept {
    trace_set_event(ctx->rcx, ctx);
    sync_set_signaled(ctx->rcx, true);
    ctx->rax = 1;
}
void ResetEvent(CPUContext* ctx) noexcept { sync_set_signaled(ctx->rcx, false); ctx->rax = 1; }
void PulseEvent(CPUContext* ctx) noexcept {
    sync_set_signaled(ctx->rcx, true);
    std::this_thread::sleep_for(std::chrono::milliseconds(2));  // let waiters wake before the reset
    sync_set_signaled(ctx->rcx, false);
    ctx->rax = 1;
}

void CreateMutex_(CPUContext* ctx) noexcept {  // (attrs, initialOwner, name)
    SyncObj o;
    o.kind = SyncObj::Mutex;
    if ((ctx->rdx & 0xFF) != 0) {
        o.owner = t_tid;
        o.recursion = 1;
    }
    ctx->rax = sync_create(o);
    trace_sync_create("Mutex", ctx->rax, ctx, "");
}

void ReleaseMutex(CPUContext* ctx) noexcept {
    std::lock_guard<std::mutex> lk(g_sync_mu);
    auto it = g_sync.find(ctx->rcx);
    if (it == g_sync.end() || it->second.owner != t_tid) { ctx->rax = 0; return; }
    if (--it->second.recursion == 0) it->second.owner = 0;
    g_sync_cv.notify_all();
    ctx->rax = 1;
}

void CreateSemaphore_(CPUContext* ctx) noexcept {  // (attrs, initial, max, name)
    SyncObj o;
    o.kind = SyncObj::Semaphore;
    o.count = static_cast<int32_t>(ctx->rdx);
    ctx->rax = sync_create(o);
    trace_sync_create("Semaphore", ctx->rax, ctx, "");
}

void ReleaseSemaphore(CPUContext* ctx) noexcept {  // (h, releaseCount, prevCountOut)
    std::lock_guard<std::mutex> lk(g_sync_mu);
    auto it = g_sync.find(ctx->rcx);
    if (it == g_sync.end()) { ctx->rax = 0; return; }
    if (ctx->r8 != 0) mem_write<uint32_t>(ctx->r8, static_cast<uint32_t>(it->second.count));
    it->second.count += static_cast<int32_t>(ctx->rdx);
    g_sync_cv.notify_all();
    ctx->rax = 1;
}

bool trace_first_time(const std::string& key);
// Diagnostic: log each distinct (caller, handle) that starts a long/infinite wait,
// so a stalled game shows which thread waits on what.
static void trace_long_wait(const char* api, CPUContext* ctx, const uint64_t* hs, uint32_t n, uint32_t ms) {
    if (ms < 20) return;
    const uint64_t ret = (ctx->rsp != 0) ? mem_read<uint64_t>(ctx->rsp) : 0;
    static std::mutex seen_mu;
    static std::unordered_map<std::string, bool> seen;
    char key[160];
    std::snprintf(key, sizeof(key), "W%llx/%llx", (unsigned long long)ret, (unsigned long long)(n ? hs[0] : 0));
    {
        std::lock_guard<std::mutex> lk(seen_mu);
        if (seen.size() >= 3000 || !seen.emplace(key, true).second) return;
    }
    char msg[240];
    std::snprintf(msg, sizeof(msg), "%s tid=%llu ret=0x%llx h0=0x%llx n=%u ms=0x%x",
                  api, (unsigned long long)t_tid, (unsigned long long)ret,
                  (unsigned long long)(n ? hs[0] : 0), n, ms);
    trace_shim_msg("LongWait", msg);
}

struct WaitRec { uint64_t h; uint64_t ret; uint32_t ms; uint32_t n; };
static std::mutex g_wait_mu;
static std::unordered_map<uint64_t, WaitRec> g_waits;  // tid -> what it is blocked on
struct WaitScope {
    uint64_t tid;
    WaitScope(uint64_t t, const WaitRec& r) : tid(t) { std::lock_guard<std::mutex> lk(g_wait_mu); g_waits[tid] = r; }
    ~WaitScope() { std::lock_guard<std::mutex> lk(g_wait_mu); g_waits.erase(tid); }
};

extern "C" void outlast_dump_waits() noexcept {
    std::vector<std::pair<uint64_t, WaitRec>> snap;
    {
        std::lock_guard<std::mutex> lk(g_wait_mu);
        for (auto& kv : g_waits) snap.push_back(kv);
    }
    for (auto& kv : snap) {
        const char* kind = "?";
        int sig = -1;
        {
            std::lock_guard<std::mutex> lk(g_sync_mu);
            auto it = g_sync.find(kv.second.h);
            if (it != g_sync.end()) {
                static const char* names[] = {"Event", "Mutex", "Semaphore", "Thread"};
                kind = names[it->second.kind];
                sig = it->second.signaled ? 1 : 0;
            }
        }
        char msg[220];
        std::snprintf(msg, sizeof(msg), "tid=%llu h0=0x%llx n=%u kind=%s signaled=%d ms=0x%x ret=0x%llx",
                      (unsigned long long)kv.first, (unsigned long long)kv.second.h, kv.second.n, kind, sig,
                      kv.second.ms, (unsigned long long)kv.second.ret);
        trace_shim_msg("WAITING", msg);
    }
}

void WaitForSingleObject(CPUContext* ctx) noexcept {
    const uint64_t h = ctx->rcx;
    trace_long_wait("WaitSingle", ctx, &h, 1, static_cast<uint32_t>(ctx->rdx));
    WaitScope ws(t_tid, WaitRec{h, ctx->rsp ? mem_read<uint64_t>(ctx->rsp) : 0, static_cast<uint32_t>(ctx->rdx), 1});
    ctx->rax = sync_wait(&h, 1, false, static_cast<uint32_t>(ctx->rdx));
}

void WaitForMultipleObjects(CPUContext* ctx) noexcept {  // (count, handles, waitAll, ms)
    const uint32_t n = std::min<uint32_t>(static_cast<uint32_t>(ctx->rcx), 64);
    uint64_t hs[64];
    for (uint32_t i = 0; i < n; ++i) hs[i] = mem_read<uint64_t>(ctx->rdx + 8ULL * i);
    trace_long_wait("WaitMulti", ctx, hs, n, static_cast<uint32_t>(ctx->r9));
    WaitScope ws(t_tid, WaitRec{n ? hs[0] : 0, ctx->rsp ? mem_read<uint64_t>(ctx->rsp) : 0, static_cast<uint32_t>(ctx->r9), n});
    ctx->rax = sync_wait(hs, n, (ctx->r8 & 0xFF) != 0, static_cast<uint32_t>(ctx->r9));
}

// Files that cannot be opened are logged so missing game data is easy to spot.
// Logs each distinct path once (up to 500), so repeated config lookups don't hide new files.
bool trace_first_time(const std::string& key) {
    static std::mutex mu;
    static std::unordered_map<std::string, bool> seen;
    std::lock_guard<std::mutex> lk(mu);
    if (seen.size() >= 500) return false;
    return seen.emplace(key, true).second;
}

void trace_open_fail(const char* what, const std::string& path, int err) {
    if (!trace_first_time(std::string("F") + path)) return;
    trace_shim_msg("FileNotFound", std::string(what) + " " + path + " raw=" + g_last_raw_path + " errno=" + std::to_string(err));
}

void CopyFileW(CPUContext* ctx) noexcept {  // (src, dst, failIfExists)
    const std::string src = utf16_to_posix_path(ctx->rcx);
    const std::string dst = utf16_to_posix_path(ctx->rdx);
    const bool fail_if_exists = (ctx->r8 & 0xFF) != 0;
    ctx->rax = 0;
    if (src.empty() || dst.empty()) { g_last_error = 2; return; }
    if (fail_if_exists && ::access(dst.c_str(), F_OK) == 0) { g_last_error = 80; return; }  // ERROR_FILE_EXISTS
    const int in = ::open(src.c_str(), O_RDONLY);
    if (in < 0) { g_last_error = 2; return; }
    const int out = ::open(dst.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out < 0) { ::close(in); g_last_error = 5; return; }
    char buf[65536];
    ssize_t n;
    bool ok = true;
    while ((n = ::read(in, buf, sizeof(buf))) > 0) {
        if (::write(out, buf, static_cast<size_t>(n)) != n) { ok = false; break; }
    }
    ::close(in);
    ::close(out);
    g_last_error = ok ? 0 : 29;
    ctx->rax = ok ? 1 : 0;
}

void OpenEventW(CPUContext* ctx) noexcept {  // no named events exist: "not found"
    g_last_error = 2;
    ctx->rax = 0;
}

void SuspendThread(CPUContext* ctx) noexcept { ctx->rax = 0; }  // previous suspend count (threads never really suspend yet)
// Threads created with CREATE_SUSPENDED wait here until ResumeThread.
static std::mutex g_susp_mu;
static std::condition_variable g_susp_cv;
static std::unordered_map<uint64_t, bool> g_susp;  // thread handle -> still suspended
void ResumeThread(CPUContext* ctx) noexcept {
    std::lock_guard<std::mutex> lk(g_susp_mu);
    auto it = g_susp.find(ctx->rcx);
    ctx->rax = (it != g_susp.end() && it->second) ? 1 : 0;
    if (it != g_susp.end()) it->second = false;
    g_susp_cv.notify_all();
}
void SetFileAttributesW(CPUContext* ctx) noexcept { ctx->rax = 1; }
void FindResourceW(CPUContext* ctx) noexcept {  // no PE resources: "not found"
    g_last_error = 1813;
    ctx->rax = 0;
}
void GetFileTime(CPUContext* ctx) noexcept {
    g_last_error = 6;
    ctx->rax = 0;
}

void WriteFile(CPUContext* ctx) noexcept {
    const uint64_t handle_id = ctx->rcx;
    const uint64_t buf_va = ctx->rdx;
    const uint32_t n = static_cast<uint32_t>(ctx->r8);
    uint32_t actual = n;  // unknown handles (stdout, pipes) pretend everything was written
    {
        std::lock_guard<std::mutex> lock(g_handle_mutex);
        auto it = g_handles.find(handle_id);
        if (it != g_handles.end() && it->second.writable && it->second.fd >= 0) {
            const ssize_t w = ::pwrite(it->second.fd, mem_translate(buf_va), n,
                                       static_cast<off_t>(it->second.offset));
            actual = (w < 0) ? 0U : static_cast<uint32_t>(w);
            it->second.offset += actual;
            it->second.size = std::max<size_t>(it->second.size, it->second.offset);
        }
    }
    if (ctx->r9 != 0) mem_write<uint32_t>(ctx->r9, actual);
    ctx->rax = 1;
}

// Mobile Performance Rule 4: Zero-Copy Streaming via read-only mmap() + MADV_SEQUENTIAL.
void CreateFileW(CPUContext* ctx) noexcept {
    const uint64_t filename_va = ctx->rcx;
    const uint32_t desired_access = static_cast<uint32_t>(ctx->rdx);
    const std::string path = utf16_to_posix_path(filename_va);

    if (path.empty()) {
        trace_open_fail("CreateFileW(empty)", path, 0);
        g_last_error = 2;  // ERROR_FILE_NOT_FOUND
        ctx->rax = kInvalidHandleValue;
        return;
    }

    const bool read_only = (desired_access & kGenericRead) != 0 && (desired_access & 0x40000000U) == 0;
    const int flags = read_only ? O_RDONLY : (O_RDWR | O_CREAT);
    int fd = ::open(path.c_str(), flags, 0644);
    if (fd < 0 && !read_only && errno == ENOENT) {
        // Writing a log/save file whose folder doesn't exist yet: create the folders, then retry.
        std::string dir = path.substr(0, path.rfind('/'));
        std::vector<std::string> parts;
        std::string cur;
        for (char c : dir + "/") {
            if (c != '/') { cur.push_back(c); continue; }
            if (cur == "..") { if (!parts.empty()) parts.pop_back(); }
            else if (!cur.empty() && cur != ".") parts.push_back(cur);
            cur.clear();
        }
        std::string acc;
        for (const auto& part : parts) {
            acc += "/" + part;
            ::mkdir(acc.c_str(), 0755);
        }
        fd = ::open(path.c_str(), flags, 0644);
    }
    if (fd < 0) {
        trace_open_fail("CreateFileW", path, errno);
        g_last_error = static_cast<uint32_t>(errno);
        ctx->rax = kInvalidHandleValue;
        return;
    }

    struct stat st{};
    if (::fstat(fd, &st) != 0) {
        ::close(fd);
        g_last_error = static_cast<uint32_t>(errno);
        ctx->rax = kInvalidHandleValue;
        return;
    }

    if (S_ISDIR(st.st_mode)) {
        // Windows refuses CreateFile on a directory (without FILE_FLAG_BACKUP_SEMANTICS).
        ::close(fd);
        trace_open_fail("CreateFileW(directory)", path, EISDIR);
        g_last_error = 5;  // ERROR_ACCESS_DENIED
        ctx->rax = kInvalidHandleValue;
        return;
    }

    MappedFileHandle handle;
    handle.fd = fd;
    handle.size = static_cast<size_t>(st.st_size);
    handle.writable = !read_only;
    handle.path = path;
    if (trace_first_time("O" + path)) trace_shim_msg("Open", path + " size=" + std::to_string(handle.size));

    if (read_only && handle.size > 0) {
        void* view = ::mmap(nullptr, handle.size, PROT_READ, MAP_PRIVATE, fd, 0);
        if (view != MAP_FAILED) {
            ::madvise(view, handle.size, MADV_SEQUENTIAL);
            handle.mapped = static_cast<const uint8_t*>(view);
        }
    }

    std::lock_guard<std::mutex> lock(g_handle_mutex);
    const uint64_t id = g_next_handle++;
    g_handles.emplace(id, handle);
    g_last_error = 0;
    ctx->rax = id;
}

void ReadFile(CPUContext* ctx) noexcept {
    const uint64_t handle_id = ctx->rcx;
    const uint64_t buffer_va = ctx->rdx;
    const uint32_t bytes_to_read = static_cast<uint32_t>(ctx->r8);
    const uint64_t bytes_read_va = ctx->r9;

    std::lock_guard<std::mutex> lock(g_handle_mutex);
    auto it = g_handles.find(handle_id);
    if (it == g_handles.end()) {
        g_last_error = 6;  // ERROR_INVALID_HANDLE
        ctx->rax = 0;
        return;
    }

    MappedFileHandle& h = it->second;
    uint32_t actual = 0;
    if (h.offset < h.size) {
        const size_t avail = h.size - h.offset;
        const size_t to_copy = std::min<size_t>(bytes_to_read, avail);
        if (h.mapped != nullptr) {
            std::memcpy(mem_translate(buffer_va), h.mapped + h.offset, to_copy);
            actual = static_cast<uint32_t>(to_copy);
        } else {
            ssize_t n = ::pread(h.fd, mem_translate(buffer_va), to_copy, static_cast<off_t>(h.offset));
            if (n > 0) {
                actual = static_cast<uint32_t>(n);
            }
        }
        h.offset += actual;
    }

    if (bytes_read_va != 0) {
        mem_write<uint32_t>(bytes_read_va, actual);
    }
    // Progress marker for big files: one line each time a read crosses a new 4 MiB boundary.
    if (h.size > (8U << 20) && (h.offset >> 22) != ((h.offset - actual) >> 22)) {
        trace_shim_msg("ReadProgress", std::to_string(h.offset >> 20) + "MiB/" + std::to_string(h.size >> 20) + "MiB " + h.path);
    }
    static std::atomic<int> traced{0};
    if (h.reads < 3 && traced.fetch_add(1, std::memory_order_relaxed) < 250) {
        ++h.reads;
        char line[200];
        uint32_t first4 = 0;
        if (actual >= 4) std::memcpy(&first4, mem_translate(buffer_va), 4);
        std::snprintf(line, sizeof(line), " asked=%u got=%u size=%zu endoff=%zu first4=%08x file=",
                      bytes_to_read, actual, h.size, h.offset, first4);
        trace_shim_msg("ReadFile", std::string(line) + h.path);
    }
    g_last_error = 0;
    ctx->rax = 1;
}

void SetFilePointer(CPUContext* ctx) noexcept {
    const uint64_t handle_id = ctx->rcx;
    const int32_t dist = static_cast<int32_t>(ctx->rdx);
    const uint64_t dist_high_va = ctx->r8;
    const uint32_t method = static_cast<uint32_t>(ctx->r9);

    int64_t full_dist = dist;
    if (dist_high_va != 0) {
        const int32_t high = mem_read<int32_t>(dist_high_va);
        full_dist = (static_cast<int64_t>(high) << 32) | static_cast<uint32_t>(dist);
    }

    std::lock_guard<std::mutex> lock(g_handle_mutex);
    auto it = g_handles.find(handle_id);
    if (it == g_handles.end()) {
        g_last_error = 6;
        ctx->rax = 0xFFFFFFFFU;
        return;
    }

    MappedFileHandle& h = it->second;
    int64_t next = static_cast<int64_t>(h.offset);
    if (method == kFileBegin) {
        next = full_dist;
    } else if (method == kFileCurrent) {
        next += full_dist;
    } else if (method == kFileEnd) {
        next = static_cast<int64_t>(h.size) + full_dist;
    }

    if (next < 0) {
        g_last_error = 131;  // ERROR_NEGATIVE_SEEK
        ctx->rax = 0xFFFFFFFFU;
        return;
    }

    h.offset = static_cast<size_t>(next);
    if (dist_high_va != 0) {
        mem_write<int32_t>(dist_high_va, static_cast<int32_t>(next >> 32));
    }
    ctx->rax = static_cast<uint32_t>(next & 0xFFFFFFFFULL);
}

void GetFileSizeEx(CPUContext* ctx) noexcept {
    const uint64_t handle_id = ctx->rcx;
    const uint64_t size_out_va = ctx->rdx;

    std::lock_guard<std::mutex> lock(g_handle_mutex);
    auto it = g_handles.find(handle_id);
    if (it == g_handles.end() || size_out_va == 0) {
        g_last_error = 6;
        ctx->rax = 0;
        return;
    }
    mem_write<uint64_t>(size_out_va, static_cast<uint64_t>(it->second.size));
    ctx->rax = 1;
}

void GetFileSize(CPUContext* ctx) noexcept {
    const uint64_t handle_id = ctx->rcx;
    const uint64_t high_out_va = ctx->rdx;

    std::lock_guard<std::mutex> lock(g_handle_mutex);
    auto it = g_handles.find(handle_id);
    if (it == g_handles.end()) {
        g_last_error = 6;  // ERROR_INVALID_HANDLE
        ctx->rax = 0xFFFFFFFFU;
        return;
    }
    const uint64_t size = static_cast<uint64_t>(it->second.size);
    if (high_out_va != 0) {
        mem_write<uint32_t>(high_out_va, static_cast<uint32_t>(size >> 32));
    }
    g_last_error = 0;
    ctx->rax = static_cast<uint32_t>(size);
}

void GetTempPathW(CPUContext* ctx) noexcept {
    static constexpr char16_t kTemp[] = u"C:\\Temp\\";
    constexpr uint32_t kChars = sizeof(kTemp) / sizeof(char16_t);  // includes NUL
    const uint32_t capacity = static_cast<uint32_t>(ctx->rcx);
    if (ctx->rdx != 0 && capacity >= kChars) {
        std::memcpy(mem_translate(ctx->rdx), kTemp, sizeof(kTemp));
        ctx->rax = kChars - 1;
    } else {
        ctx->rax = kChars;
    }
}

void CloseHandle(CPUContext* ctx) noexcept {
    const uint64_t handle_id = ctx->rcx;
    {
        std::lock_guard<std::mutex> sl(g_sync_mu);
        if (g_sync.erase(handle_id) != 0) {
            ctx->rax = 1;
            return;
        }
    }
    std::lock_guard<std::mutex> lock(g_handle_mutex);
    auto it = g_handles.find(handle_id);
    if (it == g_handles.end()) {
        ctx->rax = 0;
        return;
    }
    if (it->second.mapped != nullptr) {
        ::munmap(const_cast<uint8_t*>(it->second.mapped), it->second.size);
    }
    if (it->second.fd >= 0) {
        ::close(it->second.fd);
    }
    g_handles.erase(it);
    ctx->rax = 1;
}

void QueryPerformanceCounter(CPUContext* ctx) noexcept {
    struct timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    const uint64_t ns = static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL +
                        static_cast<uint64_t>(ts.tv_nsec);
    if (ctx->rcx != 0) {
        mem_write<uint64_t>(ctx->rcx, ns);
    }
    ctx->rax = 1;
}

void QueryPerformanceFrequency(CPUContext* ctx) noexcept {
    if (ctx->rcx != 0) {
        mem_write<uint64_t>(ctx->rcx, kQpcFrequencyHz);
    }
    ctx->rax = 1;
}

void GetTickCount(CPUContext* ctx) noexcept {
    struct timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    const uint64_t ms = static_cast<uint64_t>(ts.tv_sec) * 1000ULL +
                        static_cast<uint64_t>(ts.tv_nsec) / 1000000ULL;
    ctx->rax = static_cast<uint32_t>(ms);
}

void Sleep(CPUContext* ctx) noexcept {
    const uint32_t ms = static_cast<uint32_t>(ctx->rcx);
    if (ms > 0) {
        ::usleep(static_cast<useconds_t>(ms) * 1000U);
    }
    ctx->rax = 0;
}

// Mobile Performance Rule 5: Dynamic 3-tier CPU affinity (0x03 OS/audio, 0x0C workers, 0xF0 big cores).
void SetThreadAffinityMask(CPUContext* ctx) noexcept {
    const uint64_t requested_mask = ctx->rdx;
    const CpuTopology& topo = get_topology();

    uint64_t effective_mask = requested_mask;
    if (requested_mask == 0 || requested_mask == kMaskGameRenderBig) {
        effective_mask = topo.big_core_mask;
    } else if (requested_mask == kMaskOsAudioIo) {
        effective_mask = topo.os_audio_mask;
    } else if (requested_mask == kMaskUe3Workers) {
        effective_mask = topo.worker_mask;
    }

    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    for (int cpu = 0; cpu < topo.num_cpus; ++cpu) {
        if ((effective_mask & (1ULL << cpu)) != 0) {
            CPU_SET(cpu, &cpuset);
        }
    }
    ::sched_setaffinity(0, sizeof(cpuset), &cpuset);
    ctx->rax = effective_mask;
}

void VirtualAlloc(CPUContext* ctx) noexcept {
    const uint64_t addr = ctx->rcx;
    const size_t size = static_cast<size_t>(ctx->rdx);
    const uint32_t alloc_type = static_cast<uint32_t>(ctx->r8);
    if (size == 0) {
        ctx->rax = 0;
        return;
    }
    // Commit-only on an already-reserved address: keep the existing block intact.
    if (addr != 0 && (alloc_type & 0x2000U) == 0 && (alloc_type & 0x1000U) != 0) {
        ctx->rax = addr;
        return;
    }
    constexpr size_t kGranularity = 0x10000ULL;
    const size_t aligned_size = (size + 0xFFFULL) & ~0xFFFULL;
    void* raw = ::mmap(nullptr, aligned_size + kGranularity, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (raw == MAP_FAILED) {
        ctx->rax = 0;
        return;
    }
    const uintptr_t raw_addr = reinterpret_cast<uintptr_t>(raw);
    const uintptr_t aligned_addr = (raw_addr + kGranularity - 1) & ~(kGranularity - 1);
    const size_t prefix = aligned_addr - raw_addr;
    if (prefix > 0) {
        ::munmap(raw, prefix);
    }
    const size_t suffix = kGranularity - prefix;
    if (suffix > 0) {
        ::munmap(reinterpret_cast<void*>(aligned_addr + aligned_size), suffix);
    }
    ctx->rax = static_cast<uint64_t>(aligned_addr);
}

void VirtualFree(CPUContext* ctx) noexcept {
    const uint64_t addr = ctx->rcx;
    const size_t size = static_cast<size_t>(ctx->rdx);
    const uint32_t free_type = static_cast<uint32_t>(ctx->r8);
    if (addr != 0 && size > 0 && (free_type & 0x8000U) != 0) {
        ::munmap(reinterpret_cast<void*>(static_cast<uintptr_t>(addr)), size);
    }
    ctx->rax = 1;
}

void VirtualProtect(CPUContext* ctx) noexcept {
    if (ctx->r9 != 0) {
        mem_write<uint32_t>(ctx->r9, 0x04U);  // PAGE_READWRITE
    }
    ctx->rax = 1;
}

void VirtualQuery(CPUContext* ctx) noexcept {
    const uint64_t addr = ctx->rcx;
    const uint64_t mbi_va = ctx->rdx;
    const size_t len = static_cast<size_t>(ctx->r8);
    if (mbi_va == 0 || len < 48) {
        ctx->rax = 0;
        return;
    }
    const uint64_t base = addr & ~0xFFFULL;
    std::memset(mem_translate(mbi_va), 0, 48);
    mem_write<uint64_t>(mbi_va + 0, base);
    mem_write<uint64_t>(mbi_va + 8, base);
    mem_write<uint32_t>(mbi_va + 16, 0x04U);     // AllocationProtect = PAGE_READWRITE
    mem_write<uint64_t>(mbi_va + 24, 0x10000ULL);// RegionSize
    mem_write<uint32_t>(mbi_va + 32, 0x1000U);   // State = MEM_COMMIT
    mem_write<uint32_t>(mbi_va + 36, 0x04U);     // Protect = PAGE_READWRITE
    mem_write<uint32_t>(mbi_va + 40, 0x20000U);  // Type = MEM_PRIVATE
    ctx->rax = 48;
}

void GetProcessHeap(CPUContext* ctx) noexcept {
    ctx->rax = 0x1ULL;
}

void HeapCreate(CPUContext* ctx) noexcept {
    (void)ctx;
    ctx->rax = 0x1ULL;
}

void HeapDestroy(CPUContext* ctx) noexcept {
    (void)ctx;
    ctx->rax = 1;
}

void HeapAlloc(CPUContext* ctx) noexcept {
    const uint32_t flags = static_cast<uint32_t>(ctx->rdx);
    const size_t bytes = static_cast<size_t>(ctx->r8);
    void* ptr = ((flags & 0x08U) != 0) ? std::calloc(1, bytes ? bytes : 1) : std::malloc(bytes ? bytes : 1);
    ctx->rax = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ptr));
}

void HeapReAlloc(CPUContext* ctx) noexcept {
    const uint32_t flags = static_cast<uint32_t>(ctx->rdx);
    void* old_ptr = reinterpret_cast<void*>(static_cast<uintptr_t>(ctx->r8));
    const size_t new_bytes = static_cast<size_t>(ctx->r9);
    const size_t old_bytes = (old_ptr != nullptr) ? ::malloc_usable_size(old_ptr) : 0;
    void* ptr = std::realloc(old_ptr, new_bytes ? new_bytes : 1);
    if (ptr != nullptr && (flags & 0x08U) != 0 && new_bytes > old_bytes) {
        std::memset(static_cast<uint8_t*>(ptr) + old_bytes, 0, new_bytes - old_bytes);
    }
    ctx->rax = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ptr));
}

void HeapFree(CPUContext* ctx) noexcept {
    void* ptr = reinterpret_cast<void*>(static_cast<uintptr_t>(ctx->r8));
    std::free(ptr);
    ctx->rax = 1;
}

void HeapSize(CPUContext* ctx) noexcept {
    void* ptr = reinterpret_cast<void*>(static_cast<uintptr_t>(ctx->r8));
    ctx->rax = (ptr != nullptr) ? static_cast<uint64_t>(::malloc_usable_size(ptr)) : 0ULL;
}

void LocalAlloc(CPUContext* ctx) noexcept {
    const uint32_t flags = static_cast<uint32_t>(ctx->rcx);
    const size_t bytes = static_cast<size_t>(ctx->rdx);
    void* ptr = ((flags & 0x40U) != 0) ? std::calloc(1, bytes ? bytes : 1) : std::malloc(bytes ? bytes : 1);
    ctx->rax = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ptr));
}

void LocalFree(CPUContext* ctx) noexcept {
    std::free(reinterpret_cast<void*>(static_cast<uintptr_t>(ctx->rcx)));
    ctx->rax = 0;
}

void GlobalAlloc(CPUContext* ctx) noexcept {
    const uint32_t flags = static_cast<uint32_t>(ctx->rcx);
    const size_t bytes = static_cast<size_t>(ctx->rdx);
    void* ptr = ((flags & 0x40U) != 0) ? std::calloc(1, bytes ? bytes : 1) : std::malloc(bytes ? bytes : 1);
    ctx->rax = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ptr));
}

void GlobalLock(CPUContext* ctx) noexcept { ctx->rax = ctx->rcx; }
void GlobalUnlock(CPUContext* ctx) noexcept { (void)ctx; ctx->rax = 1; }

void GetLastError(CPUContext* ctx) noexcept {
    ctx->rax = g_last_error;
}

void SetLastError(CPUContext* ctx) noexcept {
    g_last_error = static_cast<uint32_t>(ctx->rcx);
    ctx->rax = 0;
}

void EncodePointer(CPUContext* ctx) noexcept { ctx->rax = ctx->rcx; }
void DecodePointer(CPUContext* ctx) noexcept { ctx->rax = ctx->rcx; }
void GetCurrentThreadId(CPUContext* ctx) noexcept { ctx->rax = t_tid; }
void GetCurrentProcessId(CPUContext* ctx) noexcept { ctx->rax = 1000ULL; }
void GetProcessId(CPUContext* ctx) noexcept { ctx->rax = 1000ULL; }
void IsDebuggerPresent(CPUContext* ctx) noexcept { ctx->rax = 0; }
void stub_zero(CPUContext* ctx) noexcept { ctx->rax = 0; }
void stub_one(CPUContext* ctx) noexcept { ctx->rax = 1; }
void stub_handle(CPUContext* ctx) noexcept { ctx->rax = 0x2001ULL; }

void GetSystemTimeAsFileTime(CPUContext* ctx) noexcept {
    if (ctx->rcx != 0) {
        struct timespec ts{};
        ::clock_gettime(CLOCK_REALTIME, &ts);
        // Windows FILETIME: 100-ns intervals since 1601-01-01
        const uint64_t ft = (static_cast<uint64_t>(ts.tv_sec) + 11644473600ULL) * 10000000ULL +
                            static_cast<uint64_t>(ts.tv_nsec) / 100ULL;
        mem_write<uint64_t>(ctx->rcx, ft);
    }
    ctx->rax = 0;
}

void GetCommandLineA(CPUContext* ctx) noexcept {
    static const char kCmdA[] = "OLGame.exe -nosound -nomovies";
    ctx->rax = reinterpret_cast<uint64_t>(kCmdA);
}

void GetCommandLineW(CPUContext* ctx) noexcept {
    static const char16_t kCmdW[] = u"OLGame.exe -nosound -nomovies";
    ctx->rax = reinterpret_cast<uint64_t>(kCmdW);
}

void GetStartupInfoW(CPUContext* ctx) noexcept {
    if (ctx->rcx != 0) {
        std::memset(mem_translate(ctx->rcx), 0, 104);
        mem_write<uint32_t>(ctx->rcx, 104U);
    }
    ctx->rax = 0;
}

void GetModuleHandle(CPUContext* ctx) noexcept {
    (void)ctx;
    ctx->rax = outlast::OL_IMAGE_BASE;
}

void GetModuleFileNameA(CPUContext* ctx) noexcept {
    static const char kExePath[] = "C:\\Outlast\\Binaries\\Win64\\OLGame.exe";
    const size_t len = sizeof(kExePath) - 1;
    if (ctx->rdx != 0 && ctx->r8 > 0) {
        const size_t copy_len = std::min<size_t>(len, static_cast<size_t>(ctx->r8) - 1);
        std::memcpy(mem_translate(ctx->rdx), kExePath, copy_len);
        mem_write<uint8_t>(ctx->rdx + copy_len, 0);
        ctx->rax = copy_len;
        return;
    }
    ctx->rax = 0;
}

void GetModuleFileNameW(CPUContext* ctx) noexcept {
    static const char16_t kExePath[] = u"C:\\Outlast\\Binaries\\Win64\\OLGame.exe";
    const size_t len = (sizeof(kExePath) / sizeof(char16_t)) - 1;
    if (ctx->rdx != 0 && ctx->r8 > 0) {
        const size_t copy_len = std::min<size_t>(len, static_cast<size_t>(ctx->r8) - 1);
        std::memcpy(mem_translate(ctx->rdx), kExePath, copy_len * sizeof(char16_t));
        mem_write<uint16_t>(ctx->rdx + copy_len * 2ULL, 0);
        ctx->rax = copy_len;
        return;
    }
    ctx->rax = 0;
}

namespace {
constexpr uint32_t kMaxTlsSlots = 64;
std::atomic<uint32_t> g_next_tls_slot{1};
thread_local std::array<uint64_t, kMaxTlsSlots> g_tls_values{};
std::atomic<uint64_t> g_unhandled_exception_filter{0};
std::atomic<uint32_t> g_error_mode{0};
std::mutex g_cwd_mutex;
std::string g_cwd_win = "C:\\Outlast\\Binaries\\Win64";

inline uint8_t* active_teb() noexcept {
    return (outlast::g_tls_teb_base != nullptr) ? outlast::g_tls_teb_base : outlast::g_teb_base;
}

inline void mirror_tls_to_teb(uint32_t idx, uint64_t val) noexcept {
    uint8_t* teb = active_teb();
    if (teb != nullptr && idx < kMaxTlsSlots) {
        std::memcpy(teb + 0x1480ULL + static_cast<size_t>(idx) * 8ULL, &val, sizeof(val));
    }
}
}  // namespace

void TlsAlloc(CPUContext* ctx) noexcept {
    const uint32_t slot = g_next_tls_slot.fetch_add(1, std::memory_order_relaxed);
    if (slot < kMaxTlsSlots) {
        g_tls_values[slot] = 0;
        mirror_tls_to_teb(slot, 0);
        ctx->rax = static_cast<uint64_t>(slot);
    } else {
        ctx->rax = 0xFFFFFFFFULL;
    }
}

void TlsGetValue(CPUContext* ctx) noexcept {
    const uint32_t idx = static_cast<uint32_t>(ctx->rcx);
    if (idx >= kMaxTlsSlots) {
        g_last_error = 87;  // ERROR_INVALID_PARAMETER
        ctx->rax = 0;
        return;
    }
    uint64_t val = g_tls_values[idx];
    uint8_t* teb = active_teb();
    if (teb != nullptr) {
        uint64_t teb_val = 0;
        std::memcpy(&teb_val, teb + 0x1480ULL + static_cast<size_t>(idx) * 8ULL, sizeof(teb_val));
        if (val == 0 && teb_val != 0) {
            val = teb_val;
            g_tls_values[idx] = teb_val;
        }
    }
    g_last_error = 0;
    ctx->rax = val;
}

void TlsSetValue(CPUContext* ctx) noexcept {
    const uint32_t idx = static_cast<uint32_t>(ctx->rcx);
    if (idx < kMaxTlsSlots) {
        g_tls_values[idx] = ctx->rdx;
        mirror_tls_to_teb(idx, ctx->rdx);
        ctx->rax = 1;
    } else {
        g_last_error = 87;
        ctx->rax = 0;
    }
}

void TlsFree(CPUContext* ctx) noexcept {
    const uint32_t idx = static_cast<uint32_t>(ctx->rcx);
    if (idx < kMaxTlsSlots) {
        g_tls_values[idx] = 0;
        mirror_tls_to_teb(idx, 0);
        ctx->rax = 1;
    } else {
        ctx->rax = 0;
    }
}

void FlsAlloc(CPUContext* ctx) noexcept {
    TlsAlloc(ctx);
}

void SetUnhandledExceptionFilter(CPUContext* ctx) noexcept {
    ctx->rax = g_unhandled_exception_filter.exchange(ctx->rcx, std::memory_order_acq_rel);
}

void UnhandledExceptionFilter(CPUContext* ctx) noexcept {
    uint32_t exc_code = 0;
    if (ctx->rcx != 0) {
        const uint64_t rec_va = mem_read<uint64_t>(ctx->rcx);
        if (rec_va != 0) {
            exc_code = mem_read<uint32_t>(rec_va);
        }
    }
#ifdef __ANDROID__
    __android_log_print(ANDROID_LOG_ERROR, "OutlastNative",
                        "KERNEL32!UnhandledExceptionFilter(code=0x%08x)", exc_code);
#endif
    std::fprintf(stderr, "KERNEL32!UnhandledExceptionFilter(code=0x%08x)\n", exc_code);
    ctx->rax = 1ULL;  // EXCEPTION_EXECUTE_HANDLER
}

void RtlCaptureContext(CPUContext* ctx) noexcept {
    if (ctx->rcx != 0) {
        uint8_t* dst = mem_translate(ctx->rcx);
        std::memset(dst, 0, 1232);
        mem_write<uint32_t>(ctx->rcx + 0x30ULL, 0x0010001FU);  // CONTEXT_AMD64 | CONTROL | INTEGER
        mem_write<uint64_t>(ctx->rcx + 0x78ULL, ctx->rax);
        mem_write<uint64_t>(ctx->rcx + 0x80ULL, ctx->rcx);
        mem_write<uint64_t>(ctx->rcx + 0x88ULL, ctx->rdx);
        mem_write<uint64_t>(ctx->rcx + 0x90ULL, ctx->rbx);
        mem_write<uint64_t>(ctx->rcx + 0x98ULL, ctx->rsp);
        mem_write<uint64_t>(ctx->rcx + 0xA0ULL, ctx->rbp);
        mem_write<uint64_t>(ctx->rcx + 0xA8ULL, ctx->rsi);
        mem_write<uint64_t>(ctx->rcx + 0xB0ULL, ctx->rdi);
        mem_write<uint64_t>(ctx->rcx + 0xB8ULL, ctx->r8);
        mem_write<uint64_t>(ctx->rcx + 0xC0ULL, ctx->r9);
        mem_write<uint64_t>(ctx->rcx + 0xC8ULL, ctx->r10);
        mem_write<uint64_t>(ctx->rcx + 0xD0ULL, ctx->r11);
        mem_write<uint64_t>(ctx->rcx + 0xD8ULL, ctx->r12);
        mem_write<uint64_t>(ctx->rcx + 0xE0ULL, ctx->r13);
        mem_write<uint64_t>(ctx->rcx + 0xE8ULL, ctx->r14);
        mem_write<uint64_t>(ctx->rcx + 0xF0ULL, ctx->r15);
        mem_write<uint64_t>(ctx->rcx + 0xF8ULL, ctx->rip);
    }
    ctx->rax = 0;
}

void RtlLookupFunctionEntry(CPUContext* ctx) noexcept {
    if (ctx->rdx != 0) {
        mem_write<uint64_t>(ctx->rdx, outlast::OL_IMAGE_BASE);
    }
    ctx->rax = 0;
}

void RtlCaptureStackBackTrace(CPUContext* ctx) noexcept {
    const int32_t frames_to_capture = static_cast<int32_t>(ctx->rdx);
    uint64_t caller_rip = ctx->rip;
    if (ctx->rsp != 0) {
        uint64_t ret_addr = mem_read<uint64_t>(ctx->rsp);
        if (ret_addr >= 0x140000000ULL && ret_addr < 0x150000000ULL) {
            caller_rip = ret_addr;
        }
    }
    if (frames_to_capture > 0 && ctx->r8 != 0) {
        const size_t n = std::min<size_t>(static_cast<size_t>(frames_to_capture), 256U);
        std::memset(mem_translate(ctx->r8), 0, n * sizeof(uint64_t));
        mem_write<uint64_t>(ctx->r8, caller_rip);
    }
    if (ctx->r9 != 0) {
        mem_write<uint32_t>(ctx->r9, 0x12345678U);
    }
    ctx->rax = (frames_to_capture > 0) ? 1ULL : 0ULL;
}

namespace {

constexpr uint64_t kModKernel32    = 0x7FFF0001ULL;
constexpr uint64_t kModPhysXLoader = 0x7FFF0002ULL;
constexpr uint64_t kModD3D9        = 0x7FFF0003ULL;
constexpr uint64_t kModUser32      = 0x7FFF0004ULL;

uint64_t resolve_module_handle(const std::string& raw_name) noexcept {
    std::string upper;
    upper.reserve(raw_name.size());
    for (char ch : raw_name) {
        if (ch == '/' || ch == '\\') {
            upper.clear();
            continue;
        }
        upper.push_back((ch >= 'a' && ch <= 'z') ? static_cast<char>(ch - 'a' + 'A') : ch);
    }
    if (upper == "KERNEL32.DLL" || upper == "KERNEL32") return kModKernel32;
    if (upper == "PHYSXLOADER64.DLL" || upper == "PHYSXLOADER64") return kModPhysXLoader;
    if (upper == "D3D9.DLL" || upper == "D3D9") return kModD3D9;
    if (upper == "USER32.DLL" || upper == "USER32") return kModUser32;
    return 0;
}

void physx_vtable_stub(CPUContext* ctx) noexcept {
    ctx->rax = 0;
    ctx->rsp += 8;
}

struct DummyNxPhysicsSDK {
    uint64_t* vtable = nullptr;
};

// PhysX interfaces have far more than 64 virtual methods; a short table leaves
// holes that the game calls as null pointers. 512 slots covers every interface we fake.
uint64_t g_dummy_physx_vtbl[512]{};
DummyNxPhysicsSDK g_dummy_nx_sdk{};
std::once_flag g_physx_once;

void ensure_physx_vtable() noexcept {
    std::call_once(g_physx_once, []() {
        const uint64_t fn_va = reinterpret_cast<uint64_t>(&physx_vtable_stub);
        outlast::register_lifted_func(fn_va, &physx_vtable_stub);
        for (auto& slot : g_dummy_physx_vtbl) {
            slot = fn_va;
        }
        g_dummy_nx_sdk.vtable = g_dummy_physx_vtbl;
    });
}

void physx_NxCreatePhysicsSDK(CPUContext* ctx) noexcept {
    trace_shim_msg("PhysX", "NxCreatePhysicsSDK called");
    ensure_physx_vtable();
    if (ctx->rsp != 0) {
        const uint64_t err_ptr = mem_read<uint64_t>(ctx->rsp + 0x28);
        if (err_ptr != 0) {
            mem_write<uint32_t>(err_ptr, 0);  // NXCE_NO_ERROR
        }
    }
    ctx->rax = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&g_dummy_nx_sdk));
    ctx->rsp += 8;
}

// NxGetCookingLib(version) returns an NxCookingInterface*. Fake object, every method returns 0.
void physx_NxGetCookingLib(CPUContext* ctx) noexcept {
    trace_shim_msg("PhysX", "NxGetCookingLib called");
    ensure_physx_vtable();
    ctx->rax = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&g_dummy_nx_sdk));
    ctx->rsp += 8;
}

void physx_stub_zero_ret(CPUContext* ctx) noexcept {
    ctx->rax = 0;
    ctx->rsp += 8;
}

// PhysXExtensions: fake object whose methods all return 0 (same dummy table as the SDK).
void physx_NxCreateExtension(CPUContext* ctx) noexcept {
    ensure_physx_vtable();
    ctx->rax = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&g_dummy_nx_sdk));
}

struct FindHandleState {
    DIR* dir = nullptr;
    std::string dir_path;
    std::string pattern;
};

std::mutex g_find_mutex;
std::unordered_map<uint64_t, FindHandleState> g_find_handles;
uint64_t g_next_find_handle = 0x50000ULL;
std::atomic<uint32_t> g_next_tid{1002};

bool match_wildcard(const char* pat, const char* name) noexcept {
    if (pat == nullptr || pat[0] == '\0' || std::strcmp(pat, "*.*") == 0 || std::strcmp(pat, "*") == 0) {
        return true;
    }
    if (pat[0] == '*' && pat[1] == '.') {
        const char* ext = std::strrchr(name, '.');
        return ext != nullptr && ::strcasecmp(ext + 1, pat + 2) == 0;
    }
    return ::strcasecmp(pat, name) == 0;
}

void fill_find_data_w(uint64_t data_va, const std::string& full_path, const char* name) noexcept {
    std::memset(mem_translate(data_va), 0, 592);
    struct stat st{};
    uint32_t attrs = 0x80U;
    if (::stat(full_path.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
        attrs = 0x10U;
    }
    mem_write<uint32_t>(data_va + 0, attrs);
    const uint64_t sz = static_cast<uint64_t>(st.st_size);
    mem_write<uint32_t>(data_va + 28, static_cast<uint32_t>(sz >> 32));
    mem_write<uint32_t>(data_va + 32, static_cast<uint32_t>(sz & 0xFFFFFFFFULL));
    for (size_t i = 0; i < 259 && name[i] != '\0'; ++i) {
        mem_write<uint16_t>(data_va + 44 + i * 2ULL, static_cast<uint8_t>(name[i]));
    }
}

}  // namespace

void LoadLibraryW(CPUContext* ctx) noexcept {
    const uint16_t* ws = (ctx->rcx != 0) ? reinterpret_cast<const uint16_t*>(mem_translate(ctx->rcx)) : nullptr;
    const std::string dll_name = utf16_to_utf8(ws, 260);
    trace_shim_msg("LoadLibraryW", dll_name);
    const uint64_t h = resolve_module_handle(dll_name);
    g_last_error = (h != 0) ? 0U : 126U;
    ctx->rax = h;
}

void LoadLibraryA(CPUContext* ctx) noexcept {
    const char* name = (ctx->rcx != 0) ? reinterpret_cast<const char*>(mem_translate(ctx->rcx)) : "";
    const std::string dll_name = name ? name : "";
    const uint64_t h = resolve_module_handle(dll_name);
    trace_shim_msg("LoadLibraryA", dll_name + " -> 0x" + [&] { char b[24]; std::snprintf(b, sizeof(b), "%llx", static_cast<unsigned long long>(h)); return std::string(b); }());
    g_last_error = (h != 0) ? 0U : 126U;
    ctx->rax = h;
}

void GetProcAddress(CPUContext* ctx) noexcept {
    const uint64_t hmod = ctx->rcx;
    const uint64_t proc_va = ctx->rdx;
    if (proc_va <= 0xFFFFULL) {
        g_last_error = 127U;
        ctx->rax = 0;
        return;
    }
    const char* proc_name = reinterpret_cast<const char*>(mem_translate(proc_va));
    if (proc_name == nullptr) {
        g_last_error = 127U;
        ctx->rax = 0;
        return;
    }
    trace_shim_msg("GetProcAddress", std::string(proc_name) + (hmod == kModPhysXLoader ? " (PhysXLoader)" : " (other module)"));
    outlast::LiftedFunc fn = nullptr;
    if (hmod == kModPhysXLoader) {
        if (std::strcmp(proc_name, "NxCreatePhysicsSDK") == 0) {
            fn = &physx_NxCreatePhysicsSDK;
        } else if (std::strcmp(proc_name, "NxGetCookingLib") == 0) {
            fn = &physx_NxGetCookingLib;
        } else {
            fn = &physx_stub_zero_ret;
        }
    }
    if (fn != nullptr) {
        const uint64_t fn_va = reinterpret_cast<uint64_t>(fn);
        outlast::register_lifted_func(fn_va, fn);
        g_last_error = 0;
        ctx->rax = fn_va;
        return;
    }
    g_last_error = 127U;
    ctx->rax = 0;
}

void GetFileAttributesW(CPUContext* ctx) noexcept {
    const std::string path = utf16_to_posix_path(ctx->rcx);
    struct stat st{};
    if (path.empty() || ::stat(path.c_str(), &st) != 0) {
        trace_open_fail("GetFileAttributesW", path, errno);
        g_last_error = 2;
        ctx->rax = 0xFFFFFFFFULL;  // INVALID_FILE_ATTRIBUTES
        return;
    }
    g_last_error = 0;
    ctx->rax = S_ISDIR(st.st_mode) ? 0x10ULL : 0x80ULL;
}

void CreateDirectoryW(CPUContext* ctx) noexcept {
    const std::string path = utf16_to_posix_path(ctx->rcx);
    if (path.empty()) {
        ctx->rax = 0;
        return;
    }
    for (size_t pos = 1; pos < path.size(); ++pos) {
        if (path[pos] == '/') {
            ::mkdir(path.substr(0, pos).c_str(), 0755);
        }
    }
    const int rc = ::mkdir(path.c_str(), 0755);
    ctx->rax = (rc == 0 || errno == EEXIST) ? 1ULL : 0ULL;
}

void FindFirstFileW(CPUContext* ctx) noexcept {
    const std::string full = utf16_to_posix_path(ctx->rcx);
    const uint64_t data_va = ctx->rdx;
    const size_t slash = full.find_last_of('/');
    const std::string dir_path = (slash != std::string::npos) ? full.substr(0, slash) : ".";
    const std::string pat = (slash != std::string::npos) ? full.substr(slash + 1) : full;
    DIR* d = ::opendir(dir_path.c_str());
    if (d == nullptr) {
        g_last_error = 2;
        ctx->rax = kInvalidHandleValue;
        return;
    }
    struct dirent* ent = nullptr;
    while ((ent = ::readdir(d)) != nullptr) {
        if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0) continue;
        if (match_wildcard(pat.c_str(), ent->d_name)) {
            if (data_va != 0) {
                fill_find_data_w(data_va, dir_path + "/" + ent->d_name, ent->d_name);
            }
            std::lock_guard<std::mutex> lock(g_find_mutex);
            const uint64_t id = g_next_find_handle++;
            g_find_handles.emplace(id, FindHandleState{d, dir_path, pat});
            g_last_error = 0;
            ctx->rax = id;
            return;
        }
    }
    ::closedir(d);
    g_last_error = 2;
    ctx->rax = kInvalidHandleValue;
}

void FindNextFileW(CPUContext* ctx) noexcept {
    const uint64_t id = ctx->rcx;
    const uint64_t data_va = ctx->rdx;
    std::lock_guard<std::mutex> lock(g_find_mutex);
    auto it = g_find_handles.find(id);
    if (it == g_find_handles.end()) {
        g_last_error = 6;
        ctx->rax = 0;
        return;
    }
    struct dirent* ent = nullptr;
    while ((ent = ::readdir(it->second.dir)) != nullptr) {
        if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0) continue;
        if (match_wildcard(it->second.pattern.c_str(), ent->d_name)) {
            if (data_va != 0) {
                fill_find_data_w(data_va, it->second.dir_path + "/" + ent->d_name, ent->d_name);
            }
            g_last_error = 0;
            ctx->rax = 1;
            return;
        }
    }
    g_last_error = 18;  // ERROR_NO_MORE_FILES
    ctx->rax = 0;
}

void FindClose(CPUContext* ctx) noexcept {
    const uint64_t id = ctx->rcx;
    std::lock_guard<std::mutex> lock(g_find_mutex);
    auto it = g_find_handles.find(id);
    if (it == g_find_handles.end()) {
        ctx->rax = 0;
        return;
    }
    if (it->second.dir != nullptr) {
        ::closedir(it->second.dir);
    }
    g_find_handles.erase(it);
    ctx->rax = 1;
}

void GetComputerNameW(CPUContext* ctx) noexcept {
    static constexpr char16_t kName[] = u"ANDROID";
    if (ctx->rcx != 0 && ctx->rdx != 0) {
        const uint32_t cap = mem_read<uint32_t>(ctx->rdx);
        const uint32_t n = std::min<uint32_t>(cap > 0 ? cap - 1 : 0, 7U);
        for (uint32_t i = 0; i < n; ++i) {
            mem_write<uint16_t>(ctx->rcx + i * 2ULL, static_cast<uint16_t>(kName[i]));
        }
        if (cap > 0) mem_write<uint16_t>(ctx->rcx + n * 2ULL, 0);
        mem_write<uint32_t>(ctx->rdx, n);
        ctx->rax = 1;
        return;
    }
    ctx->rax = 0;
}

// MSVC C++ throws arrive here with code 0xE06D7363 and a parameter block
// {magic, object, ThrowInfo}. With --eh lifted code (OUTLAST_GUEST_EH) the
// runtime finds the catch, so this function may throw GuestException.
void RaiseException(CPUContext* ctx) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "code=0x%08x", static_cast<uint32_t>(ctx->rcx));
    trace_shim_msg("RaiseException", buf);
    if (static_cast<uint32_t>(ctx->rcx) == outlast::kGuestCppExceptionCode && ctx->r9 != 0) {
        const uint64_t obj = mem_read<uint64_t>(ctx->r9 + 8);
        const uint64_t type_info = mem_read<uint64_t>(ctx->r9 + 16);
        // Throws when a lifted function catches it; returns false otherwise.
        (void)outlast::raise_guest_exception(ctx, obj, type_info);
    }
    ctx->rax = 0;
}

// Live guest threads (created by CreateThread): lets the stall detector print where each one is.
struct ThreadReg { outlast::CPUContext* ctx; uint64_t stack_base; int native_tid; };
static std::mutex g_thr_mu;
static std::unordered_map<uint32_t, ThreadReg> g_thr_reg;

// Sample where each guest thread is executing right now (native PC -> lifted function name) so a
// spinning thread can be named. SIGUSR2 handler only stores PC/LR; symbol lookup happens afterwards.
static std::atomic<uint64_t> g_samp_pc{0}, g_samp_lr{0};
static std::atomic<const char*> g_samp_api{nullptr};
extern "C" const char* outlast_tls_api_name() noexcept;
static void sample_sig(int, siginfo_t*, void* uc_) {
    auto* uc = static_cast<ucontext_t*>(uc_);
    g_samp_api.store(outlast_tls_api_name(), std::memory_order_relaxed);
#if defined(__aarch64__)
    g_samp_lr.store(uc->uc_mcontext.regs[30], std::memory_order_relaxed);
    g_samp_pc.store(uc->uc_mcontext.pc, std::memory_order_release);
#else
    (void)uc;
    g_samp_pc.store(1, std::memory_order_release);
#endif
}
static std::string sym_of(uint64_t a) {
    Dl_info di{};
    char b[200];
    if (a > 1 && ::dladdr(reinterpret_cast<void*>(a), &di) && di.dli_sname) {
        std::snprintf(b, sizeof(b), "%s+0x%llx", di.dli_sname, (unsigned long long)(a - reinterpret_cast<uint64_t>(di.dli_saddr)));
    } else {
        std::snprintf(b, sizeof(b), "0x%llx", (unsigned long long)a);
    }
    return b;
}
// Profiler naming: lifted/shim symbols by name, unresolved addresses grouped by library (or "anon") so
// driver code without symbols collapses into one line instead of thousands of 1-sample addresses.
// Lifted functions are not in the dynamic symbol table, so name them from the dispatch table.
// CI links the shard objects last, so every address from the first lifted function on is lifted.
static const char* lifted_name(uint64_t a, char (&buf)[32]) {
    using Slot = outlast::FuncDispatchTable::Slot;
    static const std::vector<std::pair<uint64_t, uint64_t>> funcs = [] {
        std::vector<std::pair<uint64_t, uint64_t>> v;
        const auto* slots = reinterpret_cast<const Slot*>(&outlast::g_func_table);  // its only member
        for (size_t i = 0; i < outlast::FuncDispatchTable::kTableCapacity; ++i)
            if (slots[i].va != 0) v.emplace_back(reinterpret_cast<uint64_t>(slots[i].fn), slots[i].va);
        std::sort(v.begin(), v.end());
        return v;
    }();
    auto it = std::upper_bound(funcs.begin(), funcs.end(), std::make_pair(a, ~uint64_t{0}));
    if (it == funcs.begin() || a - std::prev(it)->first > 0x40000) return nullptr;
    std::snprintf(buf, sizeof(buf), "sub_%016llx", static_cast<unsigned long long>(std::prev(it)->second));
    return buf;
}
// For the crash log: "sub_<va>" of the lifted function holding `a`. Call once early (a == 0) to
// build the table outside the signal handler.
extern "C" const char* outlast_lifted_name(uint64_t a, char (*buf)[32]) noexcept {
    return lifted_name(a, *buf);
}
static std::string prof_name(uint64_t a) {
    Dl_info di{};
    if (a > 1 && ::dladdr(reinterpret_cast<void*>(a), &di)) {
        if (di.dli_sname) return di.dli_sname;
        if (di.dli_fname) {
            const char* b = std::strrchr(di.dli_fname, '/');
            if (std::strstr(di.dli_fname, "liboutlast") != nullptr) {
                char buf[32];
                if (const char* n = lifted_name(a, buf)) return n;
                // Shim code with no exported symbol: the CI log lists the offsets (llvm-nm).
                std::snprintf(buf, sizeof(buf), "liboutlast+0x%llx",
                              static_cast<unsigned long long>((a - reinterpret_cast<uint64_t>(di.dli_fbase)) & ~0x7full));
                return buf;
            }
            return std::string("[lib ") + (b ? b + 1 : di.dli_fname) + "]";
        }
    }
    return "[anon]";
}
extern "C" void outlast_sample_thread_pcs() noexcept {
    struct sigaction sa{};
    sa.sa_sigaction = sample_sig;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    ::sigaction(SIGUSR2, &sa, nullptr);
    std::vector<std::pair<uint32_t, ThreadReg>> snap;
    {
        std::lock_guard<std::mutex> lk(g_thr_mu);
        for (auto& kv : g_thr_reg) snap.push_back(kv);
    }
    for (auto& kv : snap) {
        std::string line = "[PCSAMPLE] tid=" + std::to_string(kv.first);
        for (int n = 0; n < 4; ++n) {
            g_samp_pc.store(0, std::memory_order_relaxed);
            ::syscall(SYS_tgkill, ::getpid(), kv.second.native_tid, SIGUSR2);
            for (int w = 0; w < 200 && g_samp_pc.load(std::memory_order_acquire) == 0; ++w)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            const uint64_t pc = g_samp_pc.load(std::memory_order_acquire);
            if (pc == 0) { line += " (no-reply)"; break; }
            line += " " + sym_of(pc) + "<" + sym_of(g_samp_lr.load(std::memory_order_relaxed));
            std::this_thread::sleep_for(std::chrono::milliseconds(3));
        }
        trace_shim_msg("PCSAMPLE", line);
    }
}

// Boot profiler: samples every guest thread (and the game thread) about 50x/s for `seconds`
// and prints the hottest functions every 20 s as [PROFILE] lines. Diagnostics only.
static std::atomic<int> g_prof_extra_tid{0};
extern "C" void outlast_profile_add_tid(int tid) noexcept { g_prof_extra_tid.store(tid); }
extern "C" void outlast_profile_start(uint32_t seconds) noexcept {
    static std::atomic<bool> started{false};
    if (started.exchange(true)) return;
    std::thread([seconds]() {
        struct sigaction sa{};
        sa.sa_sigaction = sample_sig;
        sa.sa_flags = SA_SIGINFO | SA_RESTART;
        sigemptyset(&sa.sa_mask);
        ::sigaction(SIGUSR2, &sa, nullptr);
        std::unordered_map<std::string, uint64_t> hist;
        uint64_t total = 0;
        const auto t0 = std::chrono::steady_clock::now();
        auto last_dump = t0;
        auto dump = [&](const char* tag) {
            // Idle threads would fill the whole top list: fold every waiting sample into one total and
            // print only the interesting (running) entries.
            uint64_t waiting = 0;
            std::vector<std::pair<std::string, uint64_t>> v;
            for (auto& kv : hist) {
                const bool is_wait = kv.first.find("syscall") != std::string::npos ||
                                     kv.first.find("nanosleep") != std::string::npos ||
                                     kv.first.find("CATEGORY waiting") != std::string::npos;
                if (kv.first.find("CATEGORY waiting") != std::string::npos) waiting += kv.second;
                if (!is_wait) v.push_back(kv);
            }
            std::sort(v.begin(), v.end(), [](auto& x, auto& y) { return x.second > y.second; });
            const auto el = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - t0).count();
            std::string line = std::string(tag) + " t=" + std::to_string(el) + "s samples=" + std::to_string(total);
            trace_shim_msg("PROFILE", line);
            trace_shim_msg("PROFILE", "all threads waiting/sleeping: " + std::to_string(waiting * 1000 / std::max<uint64_t>(total, 1)) + "/1000");
            // Per-thread busy vs waiting for the main (t1001) and render (t1021) threads, plus what they wait in.
            for (const char* tn : {"t1001", "t1021"}) {
                const std::string pre = std::string(tn) + " ";
                uint64_t tw = 0, tr = 0;
                std::vector<std::pair<std::string, uint64_t>> wv;
                for (auto& kv : hist) {
                    if (kv.first.compare(0, pre.size(), pre) != 0 || kv.first.find("CATEGORY") != std::string::npos) continue;
                    const bool is_wait = kv.first.find("syscall") != std::string::npos ||
                                         kv.first.find("nanosleep") != std::string::npos;
                    if (is_wait) { tw += kv.second; wv.push_back(kv); } else tr += kv.second;
                }
                std::sort(wv.begin(), wv.end(), [](auto& x, auto& y) { return x.second > y.second; });
                const uint64_t tt = std::max<uint64_t>(tw + tr, 1);
                trace_shim_msg("PROFILE", std::string(tn) + " THREAD busy=" + std::to_string(tr * 1000 / tt) + "/1000 waiting=" +
                                              std::to_string(tw * 1000 / tt) + "/1000 (samples=" + std::to_string(tw + tr) + ")");
                for (size_t i = 0; i < wv.size() && i < 6; ++i)
                    trace_shim_msg("PROFILE", std::string(tn) + " WAIT " + std::to_string(wv[i].second * 1000 / tt) + "/1000 " + wv[i].first);
            }
            for (size_t i = 0; i < v.size() && i < 34; ++i) {
                trace_shim_msg("PROFILE", std::to_string(v[i].second * 1000 / std::max<uint64_t>(total, 1)) + "/1000 " + v[i].first);
            }
            // The render thread's own list, so the other threads cannot push its functions out.
            size_t shown = 0;
            for (size_t i = 0; i < v.size() && shown < 60; ++i) {
                if (v[i].first.compare(0, 6, "t1021 ") != 0 || v[i].first.find("CATEGORY") != std::string::npos) continue;
                ++shown;
                trace_shim_msg("PROFILE", "R " + std::to_string(v[i].second) + " " + v[i].first.substr(6));
            }
        };
        while (true) {
            const auto now = std::chrono::steady_clock::now();
            const auto el = std::chrono::duration_cast<std::chrono::seconds>(now - t0).count();
            if (el >= static_cast<long>(seconds)) break;
            std::vector<std::pair<uint32_t, int>> tids;
            {
                std::lock_guard<std::mutex> lk(g_thr_mu);
                for (auto& kv : g_thr_reg) tids.push_back({kv.first, kv.second.native_tid});
            }
            if (g_prof_extra_tid.load() != 0) tids.push_back({1001u, g_prof_extra_tid.load()});
            for (auto& t : tids) {
                g_samp_pc.store(0, std::memory_order_relaxed);
                ::syscall(SYS_tgkill, ::getpid(), t.second, SIGUSR2);
                for (int w = 0; w < 40 && g_samp_pc.load(std::memory_order_acquire) == 0; ++w)
                    std::this_thread::sleep_for(std::chrono::microseconds(100));
                const uint64_t pc = g_samp_pc.load(std::memory_order_acquire);
                if (pc == 0) continue;
                std::string name = prof_name(pc);
                const size_t sub = name.find("sub_");
                if (sub != std::string::npos && name.size() >= sub + 20) name = name.substr(sub, 20);
                if (name == "syscall" || name == "nanosleep" || name.find("futex") != std::string::npos) {
                    const char* api = g_samp_api.load(std::memory_order_relaxed);
                    name += std::string(" api=") + (api ? api : "?");
                }
                {   // per-thread category totals: lifted game code / our shims+renderer / libraries / anon
                    const char* cat = (name.compare(0, 7, "syscall") == 0 || name.compare(0, 9, "nanosleep") == 0) ? "waiting"
                                      : (name.compare(0, 4, "sub_") == 0) ? "lifted"
                                      : (name.find("outlast") != std::string::npos || name.find("d3d9") != std::string::npos) ? "shim"
                                      : (name[0] == '[') ? name.c_str() : "libc/other";
                    ++hist["t" + std::to_string(t.first) + " CATEGORY " + cat];
                }
                ++hist["t" + std::to_string(t.first) + " " + name];
                ++total;
            }
            if (now - last_dump >= std::chrono::seconds(20)) {
                dump("running");
                hist.clear();
                total = 0;
                last_dump = now;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        dump("final");
    }).detach();
}

extern "C" void outlast_dump_thread_stacks() noexcept {
    std::vector<std::pair<uint32_t, ThreadReg>> snap;
    {
        std::lock_guard<std::mutex> lk(g_thr_mu);
        for (auto& kv : g_thr_reg) snap.push_back(kv);
    }
    for (auto& kv : snap) {
        const outlast::CPUContext* c = kv.second.ctx;
        const uint64_t sb = kv.second.stack_base;
        const uint64_t rsp = c->rsp;
        char head[260];
        std::snprintf(head, sizeof(head), "tid=%u rsp=0x%llx rax=0x%llx rcx=0x%llx rdx=0x%llx rbx=0x%llx rsi=0x%llx rdi=0x%llx",
                      kv.first, (unsigned long long)rsp, (unsigned long long)c->rax, (unsigned long long)c->rcx,
                      (unsigned long long)c->rdx, (unsigned long long)c->rbx, (unsigned long long)c->rsi,
                      (unsigned long long)c->rdi);
        std::string line = head;
        if (rsp != 0 && rsp < sb && (sb - rsp) <= (2ULL << 20)) {
            int found = 0;
            for (uint64_t a = rsp; a + 8 <= sb && a < rsp + 8192 && found < 24; a += 8) {
                uint64_t v;
                std::memcpy(&v, reinterpret_cast<const void*>(a), 8);
                if (v >= 0x140000000ULL && v < 0x142100000ULL) {
                    char t[40];
                    std::snprintf(t, sizeof(t), " +%llx:%llx", (unsigned long long)(a - rsp), (unsigned long long)v);
                    line += t;
                    ++found;
                }
            }
        }
        trace_shim_msg("THREADSTACK", line);
    }
}

void CreateThread(CPUContext* ctx) noexcept {
    const uint64_t start_va = ctx->r8;
    const uint64_t param_va = ctx->r9;
    const uint64_t out_tid_va = (ctx->rsp != 0) ? mem_read<uint64_t>(ctx->rsp + 0x30) : 0ULL;
    const uint32_t tid = g_next_tid.fetch_add(1, std::memory_order_relaxed);
    if (out_tid_va != 0) {
        mem_write<uint32_t>(out_tid_va, tid);
    }
    SyncObj thread_obj;
    thread_obj.kind = SyncObj::Thread;
    const uint64_t thread_handle = sync_create(thread_obj);
    const uint32_t cflags = (ctx->rsp != 0) ? mem_read<uint32_t>(ctx->rsp + 0x28) : 0U;
    {
        char tm[160];
        std::snprintf(tm, sizeof(tm), "CreateThread h=0x%llx tid=%u start=0x%llx param=0x%llx flags=0x%x by_tid=%llu", (unsigned long long)thread_handle, tid, (unsigned long long)start_va, (unsigned long long)param_va, cflags, (unsigned long long)t_tid);
        trace_shim_msg("THREAD", tm);
    }
    if ((cflags & 0x4U) != 0) {
        std::lock_guard<std::mutex> lk(g_susp_mu);
        g_susp[thread_handle] = true;
    }
    if (start_va != 0) {
        std::thread([start_va, param_va, tid, thread_handle]() {
            t_tid = tid;
            {
                std::unique_lock<std::mutex> lk(g_susp_mu);
                g_susp_cv.wait(lk, [&] { auto it = g_susp.find(thread_handle); return it == g_susp.end() || !it->second; });
            }
            constexpr size_t kStackSz = 2ULL * 1024ULL * 1024ULL;
            void* stk = ::mmap(nullptr, kStackSz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            void* teb = ::mmap(nullptr, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (stk != MAP_FAILED && teb != MAP_FAILED) {
                uint8_t* teb_p = static_cast<uint8_t*>(teb);
                const uint64_t teb_va = reinterpret_cast<uint64_t>(teb_p);
                const uint64_t stack_base = reinterpret_cast<uint64_t>(stk) + kStackSz;
                std::memcpy(teb_p + 0x08, &stack_base, 8);
                std::memcpy(teb_p + 0x30, &teb_va, 8);
                const uint64_t tid64 = tid;
                std::memcpy(teb_p + 0x48, &tid64, 8);
                outlast::g_tls_teb_base = teb_p;
                outlast::CPUContext tctx{};
                tctx.rsp = (stack_base - 64) & ~0xFULL;
                tctx.rsp -= 8;
                outlast::mem_write<uint64_t>(tctx.rsp, 0ULL);
                tctx.gs_base = teb_va;
                tctx.rcx = param_va;
                {
                    std::lock_guard<std::mutex> lk(g_thr_mu);
                    g_thr_reg[tid] = ThreadReg{&tctx, stack_base, static_cast<int>(::syscall(SYS_gettid))};
                }
                (void)outlast::g_func_table.dispatch(start_va, &tctx);
                {
                    std::lock_guard<std::mutex> lk(g_thr_mu);
                    g_thr_reg.erase(tid);
                }
            }
            if (stk != MAP_FAILED) ::munmap(stk, kStackSz);
            if (teb != MAP_FAILED) ::munmap(teb, 8192);
            trace_shim_msg("THREAD", "exit tid=" + std::to_string(tid));
            sync_set_signaled(thread_handle, true);
        }).detach();
    } else {
        sync_set_signaled(thread_handle, true);
    }
    ctx->rax = thread_handle;
}

void TerminateProcess(CPUContext* ctx) noexcept {
    const uint32_t exit_code = static_cast<uint32_t>(ctx->rdx);
    trace_shim_msg("EXIT", "TerminateProcess code=" + std::to_string(exit_code) + " ret=0x" + [&] { char b[24]; std::snprintf(b, sizeof(b), "%llx", (unsigned long long)(ctx->rsp ? mem_read<uint64_t>(ctx->rsp) : 0)); return std::string(b); }());
#ifdef __ANDROID__
    __android_log_print(ANDROID_LOG_ERROR, "OutlastNative",
                        "KERNEL32!TerminateProcess(handle=0x%llx, exit_code=0x%x)",
                        static_cast<unsigned long long>(ctx->rcx), exit_code);
#endif
    std::fprintf(stderr, "KERNEL32!TerminateProcess(handle=0x%llx, exit_code=0x%x)\n",
                 static_cast<unsigned long long>(ctx->rcx), exit_code);
    std::fflush(nullptr);
    std::_Exit(exit_code != 0 ? static_cast<int>(exit_code) : 1);
}

void ExitProcess(CPUContext* ctx) noexcept {
    const uint32_t exit_code = static_cast<uint32_t>(ctx->rcx);
    trace_shim_msg("EXIT", "ExitProcess code=" + std::to_string(exit_code) + " ret=0x" + [&] { char b[24]; std::snprintf(b, sizeof(b), "%llx", (unsigned long long)(ctx->rsp ? mem_read<uint64_t>(ctx->rsp) : 0)); return std::string(b); }());
#ifdef __ANDROID__
    __android_log_print(ANDROID_LOG_INFO, "OutlastNative",
                        "KERNEL32!ExitProcess(exit_code=0x%x)", exit_code);
#endif
    std::fprintf(stderr, "KERNEL32!ExitProcess(exit_code=0x%x)\n", exit_code);
    std::fflush(nullptr);
    std::_Exit(static_cast<int>(exit_code));
}

void SetCriticalSectionSpinCount(CPUContext* ctx) noexcept {
    (void)ctx;
    ctx->rax = 4000ULL;
}

void SetErrorMode(CPUContext* ctx) noexcept {
    ctx->rax = static_cast<uint64_t>(g_error_mode.exchange(static_cast<uint32_t>(ctx->rcx), std::memory_order_acq_rel));
}

void GetCurrentThread(CPUContext* ctx) noexcept { (void)ctx; ctx->rax = 0xFFFFFFFFFFFFFFFEULL; }
void GetCurrentProcess(CPUContext* ctx) noexcept { (void)ctx; ctx->rax = 0xFFFFFFFFFFFFFFFFULL; }

void GetCurrentDirectoryA(CPUContext* ctx) noexcept {
    const uint32_t cap = static_cast<uint32_t>(ctx->rcx);
    std::lock_guard<std::mutex> lock(g_cwd_mutex);
    if (cap == 0 || ctx->rdx == 0) {
        ctx->rax = g_cwd_win.size() + 1;
        return;
    }
    const size_t copy_len = std::min<size_t>(g_cwd_win.size(), cap - 1);
    std::memcpy(mem_translate(ctx->rdx), g_cwd_win.data(), copy_len);
    mem_write<uint8_t>(ctx->rdx + copy_len, 0);
    ctx->rax = copy_len;
}

void GetCurrentDirectoryW(CPUContext* ctx) noexcept {
    const uint32_t cap = static_cast<uint32_t>(ctx->rcx);
    std::lock_guard<std::mutex> lock(g_cwd_mutex);
    if (cap == 0 || ctx->rdx == 0) {
        ctx->rax = g_cwd_win.size() + 1;
        return;
    }
    const size_t copy_len = std::min<size_t>(g_cwd_win.size(), cap - 1);
    for (size_t i = 0; i < copy_len; ++i) {
        mem_write<uint16_t>(ctx->rdx + i * 2ULL, static_cast<uint8_t>(g_cwd_win[i]));
    }
    mem_write<uint16_t>(ctx->rdx + copy_len * 2ULL, 0);
    ctx->rax = copy_len;
}

void SetCurrentDirectoryA(CPUContext* ctx) noexcept {
    if (ctx->rcx != 0) {
        const char* p = reinterpret_cast<const char*>(mem_translate(ctx->rcx));
        if (p != nullptr && p[0] != '\0') {
            std::lock_guard<std::mutex> lock(g_cwd_mutex);
            g_cwd_win = p;
        }
    }
    ctx->rax = 1;
}

void SetCurrentDirectoryW(CPUContext* ctx) noexcept {
    if (ctx->rcx != 0) {
        const uint64_t va = ctx->rcx;
        std::string s;
        for (size_t i = 0; i < 512; ++i) {
            const uint16_t ch = mem_read<uint16_t>(va + i * 2ULL);
            if (ch == 0) break;
            s.push_back(static_cast<char>(ch & 0x7FU));
        }
        if (!s.empty()) {
            std::lock_guard<std::mutex> lock(g_cwd_mutex);
            g_cwd_win = std::move(s);
        }
    }
    ctx->rax = 1;
}

void GetEnvironmentStringsW(CPUContext* ctx) noexcept {
    static const char16_t kEmptyEnvW[2] = {0, 0};
    ctx->rax = reinterpret_cast<uint64_t>(kEmptyEnvW);
}

void FreeEnvironmentStringsW(CPUContext* ctx) noexcept {
    (void)ctx;
    ctx->rax = 1;
}

void GetEnvironmentVariableA(CPUContext* ctx) noexcept {
    (void)ctx;
    g_last_error = 203;  // ERROR_ENVVAR_NOT_FOUND
    ctx->rax = 0;
}

void GetEnvironmentVariableW(CPUContext* ctx) noexcept {
    (void)ctx;
    g_last_error = 203;  // ERROR_ENVVAR_NOT_FOUND
    ctx->rax = 0;
}

void lstrlenA(CPUContext* ctx) noexcept {
    if (ctx->rcx == 0) {
        ctx->rax = 0;
        return;
    }
    const char* s = reinterpret_cast<const char*>(mem_translate(ctx->rcx));
    ctx->rax = (s != nullptr) ? std::strlen(s) : 0ULL;
}

void lstrlenW(CPUContext* ctx) noexcept {
    if (ctx->rcx == 0) {
        ctx->rax = 0;
        return;
    }
    size_t len = 0;
    while (mem_read<uint16_t>(ctx->rcx + len * 2ULL) != 0 && len < 65536ULL) {
        ++len;
    }
    ctx->rax = len;
}

void MultiByteToWideChar(CPUContext* ctx) noexcept {
    const uint64_t src_va = ctx->r8;
    int cb = static_cast<int>(ctx->r9);
    uint64_t dst_va = 0;
    int cch_dst = 0;
    if (ctx->rsp != 0) {
        dst_va = mem_read<uint64_t>(ctx->rsp + 0x28);
        cch_dst = static_cast<int>(mem_read<uint32_t>(ctx->rsp + 0x30));
    }
    if (src_va == 0) {
        ctx->rax = 0;
        return;
    }
    const char* src = reinterpret_cast<const char*>(mem_translate(src_va));
    const size_t len = (cb < 0) ? (std::strlen(src) + 1) : static_cast<size_t>(cb);
    if (cch_dst == 0 || dst_va == 0) {
        ctx->rax = len;
        return;
    }
    const size_t n = std::min<size_t>(len, static_cast<size_t>(cch_dst));
    for (size_t i = 0; i < n; ++i) {
        mem_write<uint16_t>(dst_va + i * 2ULL, static_cast<uint8_t>(src[i]));
    }
    ctx->rax = n;
}

void WideCharToMultiByte(CPUContext* ctx) noexcept {
    const uint64_t src_va = ctx->r8;
    int cch = static_cast<int>(ctx->r9);
    uint64_t dst_va = 0;
    int cb_dst = 0;
    if (ctx->rsp != 0) {
        dst_va = mem_read<uint64_t>(ctx->rsp + 0x28);
        cb_dst = static_cast<int>(mem_read<uint32_t>(ctx->rsp + 0x30));
    }
    if (src_va == 0) {
        ctx->rax = 0;
        return;
    }
    size_t len = 0;
    if (cch < 0) {
        while (mem_read<uint16_t>(src_va + len * 2ULL) != 0 && len < 65536ULL) {
            ++len;
        }
        ++len;
    } else {
        len = static_cast<size_t>(cch);
    }
    if (cb_dst == 0 || dst_va == 0) {
        ctx->rax = len;
        return;
    }
    const size_t n = std::min<size_t>(len, static_cast<size_t>(cb_dst));
    for (size_t i = 0; i < n; ++i) {
        const uint16_t w = mem_read<uint16_t>(src_va + i * 2ULL);
        mem_write<uint8_t>(dst_va + i, (w < 0x80U) ? static_cast<uint8_t>(w) : '?');
    }
    ctx->rax = n;
}

void GlobalMemoryStatusEx(CPUContext* ctx) noexcept {
    if (ctx->rcx != 0) {
        std::memset(mem_translate(ctx->rcx), 0, 64);
        mem_write<uint32_t>(ctx->rcx + 0, 64U);
        mem_write<uint32_t>(ctx->rcx + 4, 25U);
        mem_write<uint64_t>(ctx->rcx + 8, 8ULL << 30);
        mem_write<uint64_t>(ctx->rcx + 16, 6ULL << 30);
        mem_write<uint64_t>(ctx->rcx + 24, 8ULL << 30);
        mem_write<uint64_t>(ctx->rcx + 32, 6ULL << 30);
        mem_write<uint64_t>(ctx->rcx + 40, 0x7FFFFFFE0000ULL);
        mem_write<uint64_t>(ctx->rcx + 48, 0x7FF000000000ULL);
    }
    ctx->rax = 1;
}

void GetSystemTime(CPUContext* ctx) noexcept {
    if (ctx->rcx != 0) {
        struct timespec ts{};
        ::clock_gettime(CLOCK_REALTIME, &ts);
        struct tm tm_utc{};
        ::gmtime_r(&ts.tv_sec, &tm_utc);
        mem_write<uint16_t>(ctx->rcx + 0, static_cast<uint16_t>(tm_utc.tm_year + 1900));
        mem_write<uint16_t>(ctx->rcx + 2, static_cast<uint16_t>(tm_utc.tm_mon + 1));
        mem_write<uint16_t>(ctx->rcx + 4, static_cast<uint16_t>(tm_utc.tm_wday));
        mem_write<uint16_t>(ctx->rcx + 6, static_cast<uint16_t>(tm_utc.tm_mday));
        mem_write<uint16_t>(ctx->rcx + 8, static_cast<uint16_t>(tm_utc.tm_hour));
        mem_write<uint16_t>(ctx->rcx + 10, static_cast<uint16_t>(tm_utc.tm_min));
        mem_write<uint16_t>(ctx->rcx + 12, static_cast<uint16_t>(tm_utc.tm_sec));
        mem_write<uint16_t>(ctx->rcx + 14, static_cast<uint16_t>(ts.tv_nsec / 1000000L));
    }
    ctx->rax = 0;
}

void GetLocalTime(CPUContext* ctx) noexcept {
    GetSystemTime(ctx);
}

void SystemTimeToFileTime(CPUContext* ctx) noexcept {
    GetSystemTimeAsFileTime(ctx);
    ctx->rax = 1;
}

void OutputDebugStringA(CPUContext* ctx) noexcept {
    const char* s = reinterpret_cast<const char*>(mem_translate(ctx->rcx));
    if (s != nullptr && s[0] != '\0') {
        trace_shim_msg("OutputDebugStringA", s);
    }
    ctx->rax = 0;
}

void OutputDebugStringW(CPUContext* ctx) noexcept {
    const uint16_t* ws = reinterpret_cast<const uint16_t*>(mem_translate(ctx->rcx));
    const std::string s = utf16_to_utf8(ws);
    if (!s.empty()) {
        trace_shim_msg("OutputDebugStringW", s);
    }
    ctx->rax = 0;
}

void GetVersionExW(CPUContext* ctx) noexcept {
    if (ctx->rcx != 0) {
        mem_write<uint32_t>(ctx->rcx + 4, 6U);   // dwMajorVersion = 6 (Win7)
        mem_write<uint32_t>(ctx->rcx + 8, 1U);   // dwMinorVersion = 1
        mem_write<uint32_t>(ctx->rcx + 12, 7601U);
        mem_write<uint32_t>(ctx->rcx + 16, 2U);  // VER_PLATFORM_WIN32_NT
    }
    ctx->rax = 1;
}

void GetSystemInfo(CPUContext* ctx) noexcept {
    if (ctx->rcx != 0) {
        std::memset(mem_translate(ctx->rcx), 0, 48);
        mem_write<uint16_t>(ctx->rcx + 0, 9U);      // PROCESSOR_ARCHITECTURE_AMD64
        mem_write<uint32_t>(ctx->rcx + 4, 4096U);   // dwPageSize
        mem_write<uint64_t>(ctx->rcx + 8, 0x10000ULL);
        mem_write<uint64_t>(ctx->rcx + 16, 0x7FFFFFFEFFFFULL);
        mem_write<uint32_t>(ctx->rcx + 32, 8U);     // dwNumberOfProcessors
        mem_write<uint32_t>(ctx->rcx + 40, 65536U); // dwAllocationGranularity
    }
    ctx->rax = 0;
}

void IsProcessorFeaturePresent(CPUContext* ctx) noexcept {
    const uint32_t feat = static_cast<uint32_t>(ctx->rcx);
    // PF_XMMI_INSTRUCTIONS_AVAILABLE (6), PF_XMMI64_INSTRUCTIONS_AVAILABLE (10), PF_NX_ENABLED (12)
    ctx->rax = (feat == 6U || feat == 10U || feat == 12U || feat == 17U) ? 1ULL : 0ULL;
}

void set_asset_root(const char* root) noexcept {
    if (root == nullptr || root[0] == '\0') {
        return;
    }
    g_dynamic_asset_root = root;
    if (g_dynamic_asset_root.back() != '/') {
        g_dynamic_asset_root.push_back('/');
    }
}

void register_kernel32_shims() {
    register_shim("KERNEL32.DLL", "CreateFileW", &CreateFileW);
    register_shim("KERNEL32.DLL", "ReadFile", &ReadFile);
    register_shim("KERNEL32.DLL", "SetFilePointer", &SetFilePointer);
    register_shim("KERNEL32.DLL", "SetFilePointerEx", &SetFilePointer);
    register_shim("KERNEL32.DLL", "GetFileSizeEx", &GetFileSizeEx);
    register_shim("KERNEL32.DLL", "GetFileSize", &GetFileSize);
    register_shim("KERNEL32.DLL", "GetTempPathW", &GetTempPathW);
    register_shim("KERNEL32.DLL", "CloseHandle", &CloseHandle);
    register_shim("KERNEL32.DLL", "QueryPerformanceCounter", &QueryPerformanceCounter);
    register_shim("KERNEL32.DLL", "QueryPerformanceFrequency", &QueryPerformanceFrequency);
    register_shim("KERNEL32.DLL", "GetTickCount", &GetTickCount);
    register_shim("KERNEL32.DLL", "Sleep", &Sleep);
    register_shim("KERNEL32.DLL", "SleepEx", &Sleep);
    register_shim("KERNEL32.DLL", "SetThreadAffinityMask", &SetThreadAffinityMask);
    register_shim("KERNEL32.DLL", "VirtualAlloc", &VirtualAlloc);
    register_shim("KERNEL32.DLL", "VirtualFree", &VirtualFree);
    register_shim("KERNEL32.DLL", "VirtualProtect", &VirtualProtect);
    register_shim("KERNEL32.DLL", "VirtualQuery", &VirtualQuery);
    register_shim("KERNEL32.DLL", "GetProcessHeap", &GetProcessHeap);
    register_shim("KERNEL32.DLL", "HeapCreate", &HeapCreate);
    register_shim("KERNEL32.DLL", "HeapDestroy", &HeapDestroy);
    register_shim("KERNEL32.DLL", "HeapAlloc", &HeapAlloc);
    register_shim("KERNEL32.DLL", "HeapReAlloc", &HeapReAlloc);
    register_shim("KERNEL32.DLL", "HeapFree", &HeapFree);
    register_shim("KERNEL32.DLL", "HeapSize", &HeapSize);
    register_shim("KERNEL32.DLL", "LocalAlloc", &LocalAlloc);
    register_shim("KERNEL32.DLL", "LocalFree", &LocalFree);
    register_shim("KERNEL32.DLL", "GlobalAlloc", &GlobalAlloc);
    register_shim("KERNEL32.DLL", "GlobalLock", &GlobalLock);
    register_shim("KERNEL32.DLL", "GlobalUnlock", &GlobalUnlock);
    register_shim("KERNEL32.DLL", "GetLastError", &GetLastError);
    register_shim("KERNEL32.DLL", "SetLastError", &SetLastError);
    register_shim("KERNEL32.DLL", "EncodePointer", &EncodePointer);
    register_shim("KERNEL32.DLL", "DecodePointer", &DecodePointer);
    register_shim("KERNEL32.DLL", "GetCurrentThreadId", &GetCurrentThreadId);
    register_shim("KERNEL32.DLL", "GetCurrentProcessId", &GetCurrentProcessId);
    register_shim("KERNEL32.DLL", "GetCurrentThread", &GetCurrentThread);
    register_shim("KERNEL32.DLL", "GetCurrentProcess", &GetCurrentProcess);
    register_shim("KERNEL32.DLL", "GetProcessId", &GetProcessId);
    register_shim("KERNEL32.DLL", "IsDebuggerPresent", &IsDebuggerPresent);
    register_shim("KERNEL32.DLL", "GetSystemTimeAsFileTime", &GetSystemTimeAsFileTime);
    register_shim("KERNEL32.DLL", "GetSystemTime", &GetSystemTime);
    register_shim("KERNEL32.DLL", "GetLocalTime", &GetLocalTime);
    register_shim("KERNEL32.DLL", "SystemTimeToFileTime", &SystemTimeToFileTime);
    register_shim("KERNEL32.DLL", "GetCommandLineA", &GetCommandLineA);
    register_shim("KERNEL32.DLL", "GetCommandLineW", &GetCommandLineW);
    register_shim("KERNEL32.DLL", "GetStartupInfoW", &GetStartupInfoW);
    register_shim("KERNEL32.DLL", "GetModuleHandleA", &GetModuleHandle);
    register_shim("KERNEL32.DLL", "GetModuleHandleW", &GetModuleHandle);
    register_shim("KERNEL32.DLL", "LoadLibraryA", &LoadLibraryA);
    register_shim("KERNEL32.DLL", "LoadLibraryW", &LoadLibraryW);
    register_shim("KERNEL32.DLL", "LoadLibraryExA", &LoadLibraryA);
    register_shim("KERNEL32.DLL", "LoadLibraryExW", &LoadLibraryW);
    register_shim("KERNEL32.DLL", "GetProcAddress", &GetProcAddress);
    register_shim("KERNEL32.DLL", "GetFileAttributesW", &GetFileAttributesW);
    register_shim("KERNEL32.DLL", "CreateDirectoryW", &CreateDirectoryW);
    register_shim("KERNEL32.DLL", "FindFirstFileW", &FindFirstFileW);
    register_shim("KERNEL32.DLL", "FindNextFileW", &FindNextFileW);
    register_shim("KERNEL32.DLL", "FindClose", &FindClose);
    register_shim("KERNEL32.DLL", "GetComputerNameW", &GetComputerNameW);
    register_shim("KERNEL32.DLL", "RaiseException", &RaiseException);
    register_shim("KERNEL32.DLL", "CreateThread", &CreateThread);
    register_shim("KERNEL32.DLL", "SetStdHandle", &stub_one);
    register_shim("KERNEL32.DLL", "FormatMessageW", &stub_zero);
    register_shim("KERNEL32.DLL", "RtlCaptureContext", &RtlCaptureContext);
    register_shim("KERNEL32.DLL", "RtlLookupFunctionEntry", &RtlLookupFunctionEntry);
    register_shim("KERNEL32.DLL", "RtlCaptureStackBackTrace", &RtlCaptureStackBackTrace);
    register_shim("KERNEL32.DLL", "UnhandledExceptionFilter", &UnhandledExceptionFilter);
    register_shim("KERNEL32.DLL", "TerminateProcess", &TerminateProcess);
    register_shim("KERNEL32.DLL", "ExitProcess", &ExitProcess);
    register_shim("KERNEL32.DLL", "GetModuleFileNameA", &GetModuleFileNameA);
    register_shim("KERNEL32.DLL", "GetModuleFileNameW", &GetModuleFileNameW);
    register_shim("KERNEL32.DLL", "GetCurrentDirectoryA", &GetCurrentDirectoryA);
    register_shim("KERNEL32.DLL", "GetCurrentDirectoryW", &GetCurrentDirectoryW);
    register_shim("KERNEL32.DLL", "SetCurrentDirectoryA", &SetCurrentDirectoryA);
    register_shim("KERNEL32.DLL", "SetCurrentDirectoryW", &SetCurrentDirectoryW);
    register_shim("KERNEL32.DLL", "GetEnvironmentStringsW", &GetEnvironmentStringsW);
    register_shim("KERNEL32.DLL", "FreeEnvironmentStringsW", &FreeEnvironmentStringsW);
    register_shim("KERNEL32.DLL", "GetEnvironmentVariableA", &GetEnvironmentVariableA);
    register_shim("KERNEL32.DLL", "GetEnvironmentVariableW", &GetEnvironmentVariableW);
    register_shim("KERNEL32.DLL", "lstrlenA", &lstrlenA);
    register_shim("KERNEL32.DLL", "lstrlenW", &lstrlenW);
    register_shim("KERNEL32.DLL", "MultiByteToWideChar", &MultiByteToWideChar);
    register_shim("KERNEL32.DLL", "WideCharToMultiByte", &WideCharToMultiByte);
    register_shim("KERNEL32.DLL", "GlobalMemoryStatusEx", &GlobalMemoryStatusEx);
    register_shim("KERNEL32.DLL", "TlsAlloc", &TlsAlloc);
    register_shim("KERNEL32.DLL", "TlsGetValue", &TlsGetValue);
    register_shim("KERNEL32.DLL", "TlsSetValue", &TlsSetValue);
    register_shim("KERNEL32.DLL", "TlsFree", &TlsFree);
    register_shim("KERNEL32.DLL", "FlsAlloc", &FlsAlloc);
    register_shim("KERNEL32.DLL", "FlsGetValue", &TlsGetValue);
    register_shim("KERNEL32.DLL", "FlsSetValue", &TlsSetValue);
    register_shim("KERNEL32.DLL", "FlsFree", &TlsFree);
    register_shim("KERNEL32.DLL", "GetVersionExW", &GetVersionExW);
    register_shim("KERNEL32.DLL", "VerifyVersionInfoW", &stub_one);
    register_shim("KERNEL32.DLL", "VerSetConditionMask", &stub_one);
    register_shim("KERNEL32.DLL", "GetSystemInfo", &GetSystemInfo);
    register_shim("KERNEL32.DLL", "IsProcessorFeaturePresent", &IsProcessorFeaturePresent);
    register_shim("KERNEL32.DLL", "SetUnhandledExceptionFilter", &SetUnhandledExceptionFilter);
    register_shim("KERNEL32.DLL", "SetErrorMode", &SetErrorMode);
    register_shim("KERNEL32.DLL", "InitializeCriticalSection", &InitializeCriticalSection);
    register_shim("KERNEL32.DLL", "InitializeCriticalSectionAndSpinCount", &InitializeCriticalSectionAndSpinCount);
    register_shim("KERNEL32.DLL", "SetCriticalSectionSpinCount", &SetCriticalSectionSpinCount);
    register_shim("KERNEL32.DLL", "TryEnterCriticalSection", &TryEnterCriticalSection);
    register_shim("KERNEL32.DLL", "EnterCriticalSection", &EnterCriticalSection);
    register_shim("KERNEL32.DLL", "LeaveCriticalSection", &LeaveCriticalSection);
    register_shim("KERNEL32.DLL", "DeleteCriticalSection", &stub_zero);
    register_shim("KERNEL32.DLL", "CreateEventA", &CreateEvent_);
    register_shim("KERNEL32.DLL", "CreateEventW", &CreateEvent_);
    register_shim("KERNEL32.DLL", "CreateSemaphoreW", &CreateSemaphore_);
    register_shim("KERNEL32.DLL", "WaitForMultipleObjects", &WaitForMultipleObjects);
    register_shim("KERNEL32.DLL", "WaitForSingleObjectEx", &WaitForSingleObject);
    register_shim("KERNEL32.DLL", "WriteFile", &WriteFile);
    register_shim("KERNEL32.DLL", "OpenEventW", &OpenEventW);
    register_shim("KERNEL32.DLL", "SuspendThread", &SuspendThread);
    register_shim("KERNEL32.DLL", "ResumeThread", &ResumeThread);
    register_shim("KERNEL32.DLL", "SetFileAttributesW", &SetFileAttributesW);
    register_shim("KERNEL32.DLL", "FindResourceW", &FindResourceW);
    register_shim("KERNEL32.DLL", "GetFileTime", &GetFileTime);
    register_shim("KERNEL32.DLL", "CopyFileW", &CopyFileW);
    register_shim("PHYSXEXTENSIONS64.DLL", "NxCreateExtension", &physx_NxCreateExtension);
    register_shim("KERNEL32.DLL", "SetEvent", &SetEvent);
    register_shim("KERNEL32.DLL", "ResetEvent", &ResetEvent);
    register_shim("KERNEL32.DLL", "PulseEvent", &PulseEvent);
    register_shim("KERNEL32.DLL", "CreateMutexA", &CreateMutex_);
    register_shim("KERNEL32.DLL", "CreateMutexW", &CreateMutex_);
    register_shim("KERNEL32.DLL", "CreateSemaphoreA", &CreateSemaphore_);
    register_shim("KERNEL32.DLL", "ReleaseSemaphore", &ReleaseSemaphore);
    register_shim("KERNEL32.DLL", "ReleaseMutex", &ReleaseMutex);
    register_shim("KERNEL32.DLL", "WaitForSingleObject", &WaitForSingleObject);
    register_shim("KERNEL32.DLL", "WaitForMultipleObjectsEx", &WaitForMultipleObjects);
    register_shim("KERNEL32.DLL", "SetThreadPriority", &stub_one);
    register_shim("KERNEL32.DLL", "SetThreadIdealProcessor", &stub_zero);
    register_shim("KERNEL32.DLL", "OutputDebugStringA", &OutputDebugStringA);
    register_shim("KERNEL32.DLL", "OutputDebugStringW", &OutputDebugStringW);
}

}  // namespace outlast::shims::kernel32
