// Guest C++ exceptions (phase 2 of EH, see STUBS.md).
//
// The lifted code of a function that owns a C++ catch funclet runs its body in
// a host try/catch. A guest throw (RaiseException 0xE06D7363 or
// _CxxThrowException) walks .pdata/.xdata with shims/eh_unwind.cpp, runs the
// destructor funclets of the frames it leaves, and then throws GuestException.
// The native C++ unwinder carries it to the lifted function that owns the
// catch funclet; that function runs the funclet and jumps to the resume
// address the funclet returns in rax.
#pragma once

#include <cstdint>

namespace outlast {

struct CPUContext;

// x64 MSVC exception code for a C++ throw.
constexpr uint32_t kGuestCppExceptionCode = 0xE06D7363u;

struct GuestException {
  uint64_t catch_funclet_va = 0;  // which lifted function must handle this
  uint64_t establisher = 0;       // establisher frame of that function
  uint64_t exception_object = 0;  // guest pointer to the thrown object
  int32_t catch_obj_disp = 0;     // FuncInfo dispCatchObj
  int32_t disp_frame = 0;         // HandlerType dispFrame (unused for now)
  uint32_t adjectives = 0;
};

// Walk the guest frames from the throw site, run the unwind actions, put ctx
// into the state of the catching frame, then throw GuestException.
// Returns false when no C++ catch handles the throw (ctx is then untouched
// apart from nothing); the caller keeps its old behaviour.
// Compiled out unless OUTLAST_GUEST_EH is defined.
bool raise_guest_exception(CPUContext* ctx, uint64_t exception_object,
                           uint64_t throw_info);

// Run the catch funclet of e. Returns the resume address in the catching
// function (0 = the funclet did not continue, e.g. it rethrows).
uint64_t eh_run_catch(GuestException& e, CPUContext* ctx);

// A resume address outside the switch of its own function: log it.
void eh_unknown_resume(uint64_t resume, CPUContext* ctx);

}  // namespace outlast
