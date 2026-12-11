# Outlast Android Static Recompilation — Project Status

---

## Phase 5 Update — Assert Trace Crash Guard & Win64 Vararg Fix (2026-12-11)

### Root Causes Addressed
1. **Unmapped `rbx` Dereference (`SIGSEGV` inside `outlast_trace_assert_state`)**:
   - **File**: `android-shell/app/src/main/cpp/outlast_entry.cpp`
   - **Fix**: Replaced raw `outlast::mem_read<uint32_t>(ctx->rbx + 8ULL)` with `outlast_assert_guard::safe_guest_read<T>()` backed by `sigsetjmp` + `SIGSEGV`/`SIGBUS` recovery so stale/non-pointer `rbx` values at `0x1400a9650` (`appFailAssert`) never fault inside the logger before `iat_trace.log` flushes.
   - **UTF-16LE Assert String Decoding**: `outlast_trace_assert_state(ctx, site_va)` safely decodes UE3's `char16_t*` arguments (`rcx` = `Expr`, `rdx` = `File`, `r9` = `Format`, `r8` = `Line`) directly into `[ASSERT_TRACE]` in `/sdcard/Outlast/iat_trace.log`, alongside `[rbx+8]`, `Names.ArrayNum` (`0x141ff8fa8`), and return address `[rsp]`.
2. **Win64 Register Vararg Truncation (`r8`, `r9`, `[rsp+0x28+]`)**:
   - **File**: `shims/msvcr100_shim.cpp`
   - **Fix**: Added `win64_vararg_detail::Win64VarArgCursor` and updated `crt_sprintf` and `crt_scwprintf` so variadic arguments pull sequentially from `r8`, `r9`, and stack spill slots starting at `[rsp + 0x28]` instead of skipping register arguments.
3. **Lifter Hook Site Tagging & Syntax Check**:
   - **File**: `lifter/pe_lifter.py`
   - **Fix**: Updated `outlast_trace_assert_state(&ctx, 0x{insn.address:x}ULL)` calls and forward declarations so `[ASSERT_TRACE]` distinguishes `0x1400c172a` from `0x1400a9650`, and verified clean compilation with `py_compile`.

### Next Action After Building & Running APK
Inspect `/sdcard/Outlast/iat_trace.log` for `[ASSERT_TRACE]`:
- **If `Names.ArrayNum=0` and `rcx` reports an `FName` index assertion (`UnName.cpp`)**: UE3's `.CRT$XCA`..`.CRT$XCZ` C++ static initializers (`_initterm`) have not run (or ran before `KERNEL32` heap/TLS shims were ready); invoke `_initterm` in `outlast_entry.cpp` before `WinMain`.
- **If `rcx` reports a missing `.ini` / `GConfig` / path assertion**: Update `GetModuleFileNameW` in `kernel32_shim.cpp` so UE3 resolves `..\..\OLGame\Config\` cleanly onto `/sdcard/Outlast/`.
