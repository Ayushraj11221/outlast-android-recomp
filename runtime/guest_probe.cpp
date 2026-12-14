// Debug probes: lifter/probes.json makes the lifter call probe_hit/probe at chosen guest addresses.
#include <atomic>
#include <cstdio>
#include <initializer_list>
#include <mutex>
#include <unordered_map>

#include "cpu_context.h"

extern "C" void outlast_write_iat_trace_line(const char* line) noexcept __attribute__((weak));
extern "C" uint32_t outlast_current_tid() noexcept __attribute__((weak));

namespace outlast {

bool probe_hit(uint64_t addr) noexcept {
    static std::mutex mu;
    static std::unordered_map<uint64_t, uint64_t> hits;
    std::lock_guard<std::mutex> lk(mu);
    const uint64_t n = ++hits[addr];
    return n <= 40 || (n & 0xFFFF) == 0;  // first 40, then every 65536th hit
}

void probe(uint64_t addr, CPUContext* ctx, std::initializer_list<uint64_t> mem_addrs) noexcept {
    char buf[600];
    int len = std::snprintf(buf, sizeof(buf),
        "[PROBE] tid=%u at=0x%llx rax=%llx rcx=%llx rdx=%llx rbx=%llx rsi=%llx rdi=%llx rbp=%llx r8=%llx",
        outlast_current_tid ? outlast_current_tid() : 0u, (unsigned long long)addr, (unsigned long long)ctx->rax, (unsigned long long)ctx->rcx,
        (unsigned long long)ctx->rdx, (unsigned long long)ctx->rbx, (unsigned long long)ctx->rsi,
        (unsigned long long)ctx->rdi, (unsigned long long)ctx->rbp, (unsigned long long)ctx->r8);
    for (uint64_t a : mem_addrs) {
        if (len >= static_cast<int>(sizeof(buf)) - 40) break;
        unsigned long long v = a > 0x10000 ? mem_read<uint64_t>(a) : 0;
        len += std::snprintf(buf + len, sizeof(buf) - len, " [%llx]=%llx", (unsigned long long)(a & 0xFFF), v);
    }
    if (outlast_write_iat_trace_line != nullptr) outlast_write_iat_trace_line(buf);
}

}  // namespace outlast
