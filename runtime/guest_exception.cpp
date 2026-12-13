// Guest C++ exceptions. See runtime/guest_exception.h and STUBS.md.
#include "guest_exception.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>

#include "cpu_context.h"

#ifdef __ANDROID__
#include <android/log.h>
#endif

#ifdef OUTLAST_GUEST_EH
#include "../shims/eh_unwind.h"
#endif

namespace outlast {
namespace {

void eh_log(const char* text) {
#ifdef __ANDROID__
  __android_log_print(ANDROID_LOG_INFO, "outlast-eh", "%s", text);
#else
  std::fprintf(stderr, "[EH] %s\n", text);
#endif
}

void eh_log_hex(const char* what, uint64_t a, uint64_t b) {
  char buf[192];
  std::snprintf(buf, sizeof(buf), "%s 0x%llx 0x%llx", what,
                static_cast<unsigned long long>(a),
                static_cast<unsigned long long>(b));
  eh_log(buf);
}

#ifdef OUTLAST_GUEST_EH

void ctx_to_regs(const CPUContext& c, eh::Regs& r) {
  r.r[0] = c.rax;
  r.r[1] = c.rcx;
  r.r[2] = c.rdx;
  r.r[3] = c.rbx;
  r.r[4] = c.rsp;
  r.r[5] = c.rbp;
  r.r[6] = c.rsi;
  r.r[7] = c.rdi;
  r.r[8] = c.r8;
  r.r[9] = c.r9;
  r.r[10] = c.r10;
  r.r[11] = c.r11;
  r.r[12] = c.r12;
  r.r[13] = c.r13;
  r.r[14] = c.r14;
  r.r[15] = c.r15;
  r.rip = c.rip;
  for (int i = 0; i < 16; ++i) r.xmm_lo[i] = c.xmm[i].u64[0];
}

void regs_to_ctx(const eh::Regs& r, CPUContext& c) {
  c.rax = r.r[0];
  c.rcx = r.r[1];
  c.rdx = r.r[2];
  c.rbx = r.r[3];
  c.rsp = r.r[4];
  c.rbp = r.r[5];
  c.rsi = r.r[6];
  c.rdi = r.r[7];
  c.r8 = r.r[8];
  c.r9 = r.r[9];
  c.r10 = r.r[10];
  c.r11 = r.r[11];
  c.r12 = r.r[12];
  c.r13 = r.r[13];
  c.r14 = r.r[14];
  c.r15 = r.r[15];
  c.rip = r.rip;
  for (int i = 0; i < 16; ++i) c.xmm[i].u64[0] = r.xmm_lo[i];
}

// Read .pdata/.xdata locations from the PE headers that the loader copied into
// g_mem_base. The memory reader goes through mem_translate so it also reads the
// guest stack and heap.
bool build_memory(eh::Memory& m) {
  if (g_mem_base == nullptr) return false;
  const uint8_t* img = g_mem_base;
  if (img[0] != 'M' || img[1] != 'Z') return false;
  uint32_t pe = 0;
  std::memcpy(&pe, img + 0x3C, sizeof(pe));
  uint16_t magic = 0;
  std::memcpy(&magic, img + pe + 24, sizeof(magic));
  if (magic != 0x20B) return false;  // PE32+
  const uint8_t* dir = img + pe + 24 + 112 + 3 * 8;
  uint32_t rva = 0;
  uint32_t size = 0;
  std::memcpy(&rva, dir, sizeof(rva));
  std::memcpy(&size, dir + 4, sizeof(size));
  if (rva == 0 || size == 0) return false;

  m.image_base = OL_IMAGE_BASE;
  m.pdata_rva = rva;
  m.pdata_size = size;
  m.read = [](uint64_t va, void* dst, size_t n) -> bool {
    if (va == 0 || dst == nullptr || n == 0) return false;
    std::memcpy(dst, mem_translate(va), n);
    return true;
  };
  return true;
}

const eh::Memory* memory() {
  static std::once_flag once;
  static eh::Memory mem;
  static bool ok = false;
  std::call_once(once, [] { ok = build_memory(mem); });
  return ok ? &mem : nullptr;
}

#endif  // OUTLAST_GUEST_EH

}  // namespace

bool raise_guest_exception(CPUContext* ctx, uint64_t exception_object,
                           uint64_t throw_info) {
#ifdef OUTLAST_GUEST_EH
  if (ctx == nullptr || ctx->rsp == 0) return false;
  const eh::Memory* memp = memory();
  if (memp == nullptr) {
    eh_log("no .pdata (image not loaded)");
    return false;
  }
  const eh::Memory& mem = *memp;

  eh::Regs at_throw;
  ctx_to_regs(*ctx, at_throw);
  const uint64_t ret_va = mem_read<uint64_t>(ctx->rsp);
  if (ret_va == 0) {
    eh_log("throw with no return address on the stack");
    return false;
  }
  at_throw.rip = ret_va;
  at_throw.r[4] = ctx->rsp + 8;  // as if the throwing call had returned

  eh::CatchResult res =
      eh::find_cxx_catch(mem, at_throw, throw_info, exception_object);
  if (!res.found) return false;

  eh_log_hex("catch", res.catch_funclet_va, res.establisher);
  eh::run_unwind_actions(res, ctx);
  regs_to_ctx(res.regs_at_frame, *ctx);

  GuestException e;
  e.catch_funclet_va = res.catch_funclet_va;
  e.establisher = res.establisher;
  e.exception_object = exception_object;
  e.catch_obj_disp = res.catch_obj_disp;
  e.disp_frame = res.disp_frame;
  e.adjectives = res.adjectives;
  throw e;
#else
  (void)ctx;
  (void)exception_object;
  (void)throw_info;
  return false;
#endif
}

uint64_t eh_run_catch(GuestException& e, CPUContext* ctx) {
  if (ctx == nullptr || e.establisher == 0) return 0;
  const int32_t disp = e.catch_obj_disp;
  // _CxxFrameHandler3 leaves the thrown object pointer in the frame slot that
  // FuncInfo names, then passes that slot to the funclet in rcx.
  if (disp != 0) {
    mem_write<uint64_t>(e.establisher + static_cast<uint64_t>(disp),
                        e.exception_object);
    ctx->rcx = e.establisher + static_cast<uint64_t>(disp);
  } else {
    ctx->rcx = 0;
  }
  ctx->rdx = e.establisher;

  const uint64_t base = ctx->rsp;
  ctx->rsp = base - 8;
  mem_write<uint64_t>(ctx->rsp, 0);
  const bool ran = g_func_table.dispatch(e.catch_funclet_va, ctx);
  if (!ran) eh_log_hex("catch funclet is not a lifted function", e.catch_funclet_va, 0);
  const uint64_t resume = ran ? ctx->rax : 0;
  ctx->rsp = base;
  return resume;
}

void eh_unknown_resume(uint64_t resume, CPUContext* ctx) {
  eh_log_hex("resume address not in the lifted function", resume,
             ctx != nullptr ? ctx->rsp : 0);
}

}  // namespace outlast
