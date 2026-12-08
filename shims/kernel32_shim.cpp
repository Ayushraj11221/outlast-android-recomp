#include "../runtime/cpu_context.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <sched.h>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <unordered_map>

namespace outlast::shims::kernel32 {

namespace {

constexpr uint64_t kInvalidHandleValue = 0xFFFFFFFFFFFFFFFFULL;
constexpr uint32_t kGenericRead = 0x80000000U;
constexpr uint32_t kFileBegin = 0;
constexpr uint32_t kFileCurrent = 1;
constexpr uint32_t kFileEnd = 2;
constexpr uint64_t kQpcFrequencyHz = 1000000000ULL;  // 1 GHz (nanosecond clock_gettime)
constexpr const char* kAndroidAssetRoot = "/sdcard/Download/Outlast/";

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

    // Strip leading Windows drive letter (e.g., "C:/") or relative "../" prefixes.
    if (raw.size() >= 2 && raw[1] == ':') {
        raw = raw.substr(2);
    }
    while (raw.rfind("../", 0) == 0) {
        raw = raw.substr(3);
    }
    while (!raw.empty() && raw[0] == '/') {
        raw.erase(raw.begin());
    }

    return std::string(kAndroidAssetRoot) + raw;
}

}  // namespace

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

// Mobile Performance Rule 5: Pin critical UE3 threads to Cortex-A720 big cores (CPUs 4..7).
void SetThreadAffinityMask(CPUContext* ctx) noexcept {
    const uint64_t requested_mask = ctx->rdx;
    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);

    const uint64_t effective_mask = (requested_mask != 0) ? requested_mask : 0xF0ULL;
    for (int cpu = 0; cpu < 8; ++cpu) {
        if ((effective_mask & (1ULL << cpu)) != 0) {
            CPU_SET(cpu, &cpuset);
        }
    }
    ::sched_setaffinity(0, sizeof(cpuset), &cpuset);
    ctx->rax = effective_mask;
}

void VirtualAlloc(CPUContext* ctx) noexcept {
    const size_t size = static_cast<size_t>(ctx->rdx);
    if (size == 0) {
        ctx->rax = 0;
        return;
    }
    void* mem = ::mmap(nullptr, size, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    ctx->rax = (mem == MAP_FAILED) ? 0 : static_cast<uint64_t>(reinterpret_cast<uintptr_t>(mem));
}

void VirtualFree(CPUContext* ctx) noexcept {
    const uint64_t addr = ctx->rcx;
    const size_t size = static_cast<size_t>(ctx->rdx);
    if (addr != 0 && size > 0) {
        ::munmap(reinterpret_cast<void*>(static_cast<uintptr_t>(addr)), size);
    }
    ctx->rax = 1;
}

void GetProcessHeap(CPUContext* ctx) noexcept {
    ctx->rax = 0x1ULL;
}

void HeapAlloc(CPUContext* ctx) noexcept {
    const uint32_t flags = static_cast<uint32_t>(ctx->rdx);
    const size_t bytes = static_cast<size_t>(ctx->r8);
    void* ptr = ((flags & 0x08U) != 0) ? std::calloc(1, bytes) : std::malloc(bytes);
    ctx->rax = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ptr));
}

void HeapFree(CPUContext* ctx) noexcept {
    void* ptr = reinterpret_cast<void*>(static_cast<uintptr_t>(ctx->r8));
    std::free(ptr);
    ctx->rax = 1;
}

void GetLastError(CPUContext* ctx) noexcept {
    ctx->rax = g_last_error;
}

void SetLastError(CPUContext* ctx) noexcept {
    g_last_error = static_cast<uint32_t>(ctx->rcx);
    ctx->rax = 0;
}

}  // namespace outlast::shims::kernel32
