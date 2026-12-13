// Host test for phase 2 C++ exceptions: a guest throw inside three nested fake
// frames, with a destructor funclet in the middle frame and a catch funclet in
// the outer one. No Windows and no device needed.
//
// Build and run:
//   clang++ -std=c++20 -DOUTLAST_GUEST_EH -Ishims -Iruntime -Wall -Wextra -Werror \
//     tools/eh_throw_test/eh_throw_test.cpp runtime/guest_exception.cpp \
//     shims/eh_unwind.cpp -o /tmp/eh_throw_test && /tmp/eh_throw_test
//
// The three guest functions are hand written in the shape the lifter generates
// with --eh (see lifter/pe_lifter.py, lift_function), so this test also checks
// that the shape is legal C++ and lands on the right label.

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "../../runtime/cpu_context.h"
#include "../../runtime/guest_exception.h"

namespace {

using outlast::CPUContext;
using outlast::GuestException;

constexpr uint64_t kImageBase = 0x140000000ull;

// Guest addresses used by the synthetic image (see build_image()).
constexpr uint32_t kFuncA = 0x1000;   // owns the catch
constexpr uint32_t kFuncB = 0x1200;   // owns a destructor funclet
constexpr uint32_t kFuncC = 0x1300;   // throws
constexpr uint64_t kRetIntoA = kImageBase + 0x1060;
constexpr uint64_t kRetIntoB = kImageBase + 0x1240;
constexpr uint64_t kRetIntoC = kImageBase + 0x1310;
constexpr uint64_t kCatchFunclet = kImageBase + 0x3000;
constexpr uint64_t kDtorFunclet = kImageBase + 0x3100;
constexpr uint64_t kResume = kImageBase + 0x1080;
constexpr uint64_t kExceptionObject = kImageBase + 0x3f00;
constexpr int32_t kCatchObjDisp = 0x40;

uint64_t g_dtor_calls = 0;
uint64_t g_catch_calls = 0;
uint64_t g_resumed = 0;
bool g_dtor_ran_first = false;
bool g_a_returned = false;
bool g_unhandled = false;
uint64_t g_catch_establisher = 0;
uint64_t g_catch_arg = 0;
uint64_t g_dtor_establisher = 0;

// A lifted funclet ends with `ret`: pop the return address and return.
void fake_catch_funclet(CPUContext* ctx) {
  ++g_catch_calls;
  g_catch_arg = ctx->rcx;
  g_catch_establisher = ctx->rdx;
  ctx->rax = kResume;
  ctx->rsp += 8;
}

void fake_dtor_funclet(CPUContext* ctx) {
  ++g_dtor_calls;
  g_dtor_establisher = ctx->rdx;
  if (g_catch_calls == 0) g_dtor_ran_first = true;
  ctx->rsp += 8;
}

// ---------------------------------------------------------------- image

struct Image {
  std::vector<uint8_t> bytes;

  void u8(uint32_t off, uint8_t v) { bytes[off] = v; }
  void u16(uint32_t off, uint16_t v) { std::memcpy(&bytes[off], &v, 2); }
  void u32(uint32_t off, uint32_t v) { std::memcpy(&bytes[off], &v, 4); }
  void i32(uint32_t off, int32_t v) { std::memcpy(&bytes[off], &v, 4); }

  // Unwind info with no codes and an exception handler; data RVA follows it.
  void unwind(uint32_t rva, uint32_t handler_data_rva) {
    u8(rva, 0x09);  // version 1, UNW_FLAG_EHANDLER
    u8(rva + 1, 0);
    u8(rva + 2, 0);  // no unwind codes
    u8(rva + 3, 0);
    u32(rva + 4, 0);  // handler RVA (only the data at +8 is read)
    u32(rva + 8, handler_data_rva);
  }

  void leaf_unwind(uint32_t rva) {
    u8(rva, 0x01);  // version 1, no flags
    u8(rva + 1, 0);
    u8(rva + 2, 0);
    u8(rva + 3, 0);
  }

  void funcinfo(uint32_t rva, int32_t n_try, int32_t disp_try, int32_t n_ip,
                int32_t disp_ip, int32_t disp_unwind) {
    u32(rva, 0x19930520u);
    i32(rva + 4, 8);          // max state
    i32(rva + 8, disp_unwind);  // disp unwind map
    i32(rva + 12, n_try);
    i32(rva + 16, disp_try);
    i32(rva + 20, n_ip);
    i32(rva + 24, disp_ip);
    i32(rva + 28, 0);
  }
};

Image build_image(bool a_catches) {
  Image img;
  img.bytes.assign(0x4000, 0);
  // Minimal PE32+ header: MZ, PE, optional magic, data directory 3.
  img.u8(0, 'M');
  img.u8(1, 'Z');
  img.u32(0x3C, 0x80);
  img.u8(0x80, 'P');
  img.u8(0x81, 'E');
  img.u16(0x98, 0x20B);
  // Data directory entry 3 (.pdata) starts at pe + 24 + 112 + 24.
  img.u32(0x120, 0x2000);  // .pdata RVA
  img.u32(0x124, 3 * 12);  // .pdata size

  // .pdata
  img.u32(0x2000, kFuncA);
  img.u32(0x2004, kFuncA + 0x100);
  img.u32(0x2008, 0x2100);
  img.u32(0x200C, kFuncB);
  img.u32(0x2010, kFuncB + 0x100);
  img.u32(0x2014, 0x2110);
  img.u32(0x2018, kFuncC);
  img.u32(0x201C, kFuncC + 0x100);
  img.u32(0x2020, 0x2120);

  img.unwind(0x2100, 0x2200);  // A
  img.unwind(0x2110, 0x2300);  // B
  img.leaf_unwind(0x2120);     // C

  // A: one try block, one catch(...) funclet.
  // FuncInfo 0x2200, try map 0x2260, ip map 0x2278, unwind map 0x2280
  // (entry index = state, so state 1 is at 0x2288), handler 0x2290.
  img.funcinfo(0x2200, 1, 0x2260, 1, 0x2278, 0x2280);
  img.i32(0x2260, a_catches ? 1 : 2);  // try low
  img.i32(0x2264, a_catches ? 1 : 2);  // try high
  img.i32(0x2268, 3);                  // catch high
  img.i32(0x226C, 1);                  // n catches
  img.i32(0x2270, 0x2290);             // disp handler array
  img.i32(0x2278, 0x1050);             // ip -> state at the call site
  img.i32(0x227C, 1);
  img.i32(0x2280, -1);                 // unwind map[0]: end
  img.i32(0x2284, 0);
  img.i32(0x2288, -1);                 // unwind map[1]: no destructor, end
  img.i32(0x228C, 0);
  img.i32(0x2290, 1);                  // adjectives
  img.i32(0x2294, 0);                  // dispType 0 = catch(...)
  img.i32(0x2298, kCatchObjDisp);      // dispCatchObj
  img.i32(0x229C, static_cast<int32_t>(kCatchFunclet - kImageBase));
  img.i32(0x22A0, 0);                  // dispFrame

  // B: no try block, one destructor action at state 1 (unwind map entry 1).
  img.funcinfo(0x2300, 0, 0, 1, 0x2330, 0x2340);
  img.i32(0x2330, 0x1230);  // ip -> state 1
  img.i32(0x2334, 1);
  img.i32(0x2340, -1);                   // unwind map[0]: end
  img.i32(0x2344, 0);
  img.i32(0x2348, 0);                    // unwind map[1]: run, go to state 0
  img.i32(0x234C, static_cast<int32_t>(kDtorFunclet - kImageBase));
  return img;
}

void frame_a(CPUContext* ctx);
void frame_b(CPUContext* ctx);
void frame_c(CPUContext* ctx);

// The mirrored try/catch shape of a --eh lifted function. The resume switch is
// inside the try block, so its gotos stay inside one try region (C++ rule).
void frame_a(CPUContext* ctx) {
  uint64_t _eh_resume = 0;
  for (;;) {
    try {
      if (_eh_resume != 0) {  // came back from a catch funclet
        const uint64_t _eh_r = _eh_resume;
        _eh_resume = 0;
        switch (_eh_r) {
          case kResume:
            goto L_resume;
          default:
            break;
        }
        outlast::eh_unknown_resume(_eh_r, ctx);
        return;
      }
      frame_b(ctx);  // set by the test; see below
      g_a_returned = true;
    L_resume:
      g_resumed = 1;
    } catch (GuestException& _eh_e) {
      if (!(_eh_e.catch_funclet_va == kCatchFunclet)) throw;  // not this function's catch
      _eh_resume = outlast::eh_run_catch(_eh_e, ctx);
      if (_eh_resume == 0) return;
      continue;
    }
    return;
  }
}

void frame_c(CPUContext* ctx) {
  // Returns false when no lifted function catches the throw.
  if (!outlast::raise_guest_exception(ctx, kExceptionObject, 0)) {
    g_unhandled = true;
  }
}

void frame_b(CPUContext* ctx) { frame_c(ctx); }

// ---------------------------------------------------------------- helpers

int g_fail = 0;
int g_pass = 0;

void check(bool ok, const char* what) {
  if (ok) {
    ++g_pass;
  } else {
    ++g_fail;
    std::printf("  FAIL: %s\n", what);
  }
}

struct Stack {
  std::vector<uint8_t> mem;
  uint64_t va = 0;

  Stack() {
    mem.assign(0x2000, 0);
    va = reinterpret_cast<uint64_t>(mem.data());
  }
  void put(uint64_t off, uint64_t v) { std::memcpy(&mem[off], &v, 8); }
  uint64_t get(uint64_t off) const {
    uint64_t v = 0;
    std::memcpy(&v, &mem[off], 8);
    return v;
  }
};

}  // namespace

int main() {
  outlast::register_lifted_func(kCatchFunclet, &fake_catch_funclet);
  outlast::register_lifted_func(kDtorFunclet, &fake_dtor_funclet);

  Image img = build_image(true);
  outlast::g_mem_base = img.bytes.data();
  outlast::g_mem_span = img.bytes.size();

  Stack st;
  const uint64_t rsp0 = st.va + 0x100;
  st.put(0x100, kRetIntoC);
  st.put(0x108, kRetIntoB);
  st.put(0x110, kRetIntoA);

  CPUContext ctx{};
  ctx.rsp = rsp0;
  frame_a(&ctx);

  std::printf("throw in C, destructor in B, catch in A\n");
  std::printf("  dtor=%llu catch=%llu resumed=%llu\n",
              (unsigned long long)g_dtor_calls, (unsigned long long)g_catch_calls,
              (unsigned long long)g_resumed);
  check(g_dtor_calls == 1, "the middle frame's destructor runs once");
  check(g_dtor_ran_first, "the destructor runs before the catch funclet");
  check(g_catch_calls == 1, "the catch funclet runs once");
  check(g_resumed == 1, "the catch funclet's resume address is jumped to");
  check(!g_a_returned, "the throw did not return to the caller of frame_b");
  // Frame bases: the slot at st.va+0x108 holds C's return address, so C's frame
  // is 0x108, B's is 0x110 and A's is 0x118.
  check(g_catch_establisher == st.va + 0x118, "catch sees frame A's establisher");
  check(g_dtor_establisher == st.va + 0x110, "destructor sees frame B's establisher");
  check(g_catch_arg == st.va + 0x118 + kCatchObjDisp,
        "the funclet's rcx points at the frame's catch slot");
  check(st.get(0x118 + kCatchObjDisp) == kExceptionObject,
        "the frame's catch slot holds the thrown object");
  check(ctx.rsp == st.va + 0x118, "rsp is back at the catching frame");

  // Second case: frame A's try range does not cover the call site, so nothing
  // catches and the runtime must leave ctx alone and return false.
  Image img2 = build_image(false);
  outlast::g_mem_base = img2.bytes.data();
  outlast::g_mem_span = img2.bytes.size();

  g_dtor_calls = g_catch_calls = g_resumed = 0;
  g_unhandled = false;
  g_a_returned = false;
  Stack st2;
  const uint64_t rsp2 = st2.va + 0x100;
  st2.put(0x100, kRetIntoC);
  st2.put(0x108, kRetIntoB);
  st2.put(0x110, kRetIntoA);

  CPUContext ctx2{};
  ctx2.rsp = rsp2;
  frame_a(&ctx2);

  std::printf("throw with no matching try range\n");
  check(g_unhandled, "raise_guest_exception reports the throw as unhandled");
  check(g_catch_calls == 0, "no catch funclet runs");
  check(ctx2.rsp == rsp2, "ctx is untouched when nothing catches");

  std::printf("\n%d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
