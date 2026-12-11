#include "../runtime/cpu_context.h"
#include "shim_registry.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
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
};

std::mutex g_handle_mutex;
std::unordered_map<uint64_t, MappedFileHandle> g_handles;
uint64_t g_next_handle = 0x1000ULL;
thread_local uint32_t g_last_error = 0;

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

    if (raw.size() >= 2 && raw[1] == ':') {
        raw = raw.substr(2);
    }
    while (raw.rfind("../", 0) == 0) {
        raw = raw.substr(3);
    }
    while (!raw.empty() && raw[0] == '/') {
        raw.erase(raw.begin());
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

// Mobile Performance Rule 4: Zero-Copy Streaming via read-only mmap() + MADV_SEQUENTIAL.
void CreateFileW(CPUContext* ctx) noexcept {
    const uint64_t filename_va = ctx->rcx;
    const uint32_t desired_access = static_cast<uint32_t>(ctx->rdx);
    const std::string path = utf16_to_posix_path(filename_va);

    if (path.empty()) {
        g_last_error = 2;  // ERROR_FILE_NOT_FOUND
        ctx->rax = kInvalidHandleValue;
        return;
    }

    const bool read_only = (desired_access & kGenericRead) != 0 && (desired_access & 0x40000000U) == 0;
    const int flags = read_only ? O_RDONLY : (O_RDWR | O_CREAT);
    const int fd = ::open(path.c_str(), flags, 0644);
    if (fd < 0) {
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

    MappedFileHandle handle;
    handle.fd = fd;
    handle.size = static_cast<size_t>(st.st_size);
    handle.writable = !read_only;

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
    static int traced = 0;
    if (traced < 40) {
        ++traced;
        char line[160];
        std::snprintf(line, sizeof(line), "asked=%u got=%u size=%zu offset=%zu from=0x%llx",
                      bytes_to_read, actual, h.size, h.offset,
                      static_cast<unsigned long long>(mem_read<uint64_t>(ctx->rsp)));
        trace_shim_msg("ReadFile", line);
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
void GetCurrentThreadId(CPUContext* ctx) noexcept { ctx->rax = 1001ULL; }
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

void LoadLibraryW(CPUContext* ctx) noexcept {
    const uint16_t* ws = (ctx->rcx != 0) ? reinterpret_cast<const uint16_t*>(mem_translate(ctx->rcx)) : nullptr;
    const std::string dll_name = utf16_to_utf8(ws, 260);
    trace_shim_msg("LoadLibraryW", dll_name);
    g_last_error = 126U;  // ERROR_MOD_NOT_FOUND
    ctx->rax = 0;
}

void LoadLibraryA(CPUContext* ctx) noexcept {
    const char* name = (ctx->rcx != 0) ? reinterpret_cast<const char*>(mem_translate(ctx->rcx)) : "";
    trace_shim_msg("LoadLibraryA", name ? name : "");
    g_last_error = 126U;  // ERROR_MOD_NOT_FOUND
    ctx->rax = 0;
}

void TerminateProcess(CPUContext* ctx) noexcept {
    const uint32_t exit_code = static_cast<uint32_t>(ctx->rdx);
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
    register_shim("KERNEL32.DLL", "InitializeCriticalSection", &stub_zero);
    register_shim("KERNEL32.DLL", "InitializeCriticalSectionAndSpinCount", &stub_one);
    register_shim("KERNEL32.DLL", "SetCriticalSectionSpinCount", &SetCriticalSectionSpinCount);
    register_shim("KERNEL32.DLL", "TryEnterCriticalSection", &stub_one);
    register_shim("KERNEL32.DLL", "EnterCriticalSection", &stub_zero);
    register_shim("KERNEL32.DLL", "LeaveCriticalSection", &stub_zero);
    register_shim("KERNEL32.DLL", "DeleteCriticalSection", &stub_zero);
    register_shim("KERNEL32.DLL", "CreateEventA", &stub_handle);
    register_shim("KERNEL32.DLL", "CreateEventW", &stub_handle);
    register_shim("KERNEL32.DLL", "SetEvent", &stub_one);
    register_shim("KERNEL32.DLL", "ResetEvent", &stub_one);
    register_shim("KERNEL32.DLL", "PulseEvent", &stub_one);
    register_shim("KERNEL32.DLL", "CreateMutexA", &stub_handle);
    register_shim("KERNEL32.DLL", "CreateMutexW", &stub_handle);
    register_shim("KERNEL32.DLL", "CreateSemaphoreA", &stub_handle);
    register_shim("KERNEL32.DLL", "ReleaseSemaphore", &stub_one);
    register_shim("KERNEL32.DLL", "ReleaseMutex", &stub_one);
    register_shim("KERNEL32.DLL", "WaitForSingleObject", &stub_zero);
    register_shim("KERNEL32.DLL", "WaitForMultipleObjectsEx", &stub_zero);
    register_shim("KERNEL32.DLL", "SetThreadPriority", &stub_one);
    register_shim("KERNEL32.DLL", "SetThreadIdealProcessor", &stub_zero);
    register_shim("KERNEL32.DLL", "OutputDebugStringA", &OutputDebugStringA);
    register_shim("KERNEL32.DLL", "OutputDebugStringW", &OutputDebugStringW);
}

}  // namespace outlast::shims::kernel32
