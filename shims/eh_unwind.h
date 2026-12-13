// Windows x64 exception unwinder (plain C++17).
// Reads .pdata/.xdata through a caller-supplied memory reader.
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace outlast {

// Declared here so this header stays free of mmap and platform includes.
struct alignas(64) CPUContext;

namespace eh {

// Memory access to the guest image. va is an absolute guest address.
struct Memory {
  std::function<bool(uint64_t va, void* dst, size_t n)> read;
  uint64_t image_base = 0;
  uint32_t pdata_rva = 0;
  uint32_t pdata_size = 0;
};

// r index is the x64 order: 0 rax, 1 rcx, 2 rdx, 3 rbx, 4 rsp,
// 5 rbp, 6 rsi, 7 rdi, 8-15 r8-r15.
struct Regs {
  uint64_t r[16] = {};
  uint64_t rip = 0;
  uint64_t xmm_lo[16] = {};
};

// One destructor funclet to run.
struct UnwindAction {
  uint64_t funclet_va = 0;
  uint64_t establisher = 0;
  // rsp inside the frame that owns this funclet. 0 = use regs_at_frame.
  uint64_t frame_rsp = 0;
};

struct CatchResult {
  bool found = false;
  uint64_t establisher = 0;
  uint64_t catch_funclet_va = 0;
  uint64_t func_begin_va = 0;
  int32_t catch_obj_disp = 0;
  int32_t disp_frame = 0;
  uint32_t adjectives = 0;
  int try_low = 0;
  int try_high = 0;
  int catch_high = 0;
  int frames_unwound = 0;
  Regs regs_at_frame;
  std::vector<UnwindAction> unwind_actions;
};

// Binary search of .pdata. Returns the RVAs of the entry that covers va.
bool find_runtime_function(const Memory& mem, uint64_t va, uint32_t& begin_rva,
                           uint32_t& end_rva, uint32_t& unwind_rva);

// One frame. in.rip is the return address (or the call site). out holds the
// caller state: out.rip = return address, out.r[4] = rsp after the return.
// handler_va / handler_data_va are zero when the frame has no handler.
bool virtual_unwind(const Memory& mem, const Regs& in, Regs& out,
                    uint64_t& establisher, uint64_t& handler_va,
                    uint64_t& handler_data_va);

// Walk frames from the throw site and find the C++ catch that handles the
// throw. at_throw.rip is the return address into the function that called
// _CxxThrowException; at_throw.r[4] is rsp after that return.
CatchResult find_cxx_catch(const Memory& mem, const Regs& at_throw,
                           uint64_t throw_info_va, uint64_t exception_object);

// Run the cleanup funclets of res.unwind_actions, from the newest action to
// the oldest one (that is the order MSVC uses). Each funclet is called
// through outlast::g_func_table with rdx = the establisher frame of that
// action and a zero return address pushed on the guest stack (x64 requires
// one word at [rsp] on entry). After each call the registers are restored
// from res.regs_at_frame. A funclet that is not in the dispatch table is
// skipped. ctx must not be null; a null ctx is a no-op.
void run_unwind_actions(CatchResult& res, CPUContext* ctx);

}  // namespace eh
}  // namespace outlast
