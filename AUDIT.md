# Outlast Android recomp: read-only audit

Date: 2026-12-13
Scope: `STATUS.md`, `STUBS.md`, `HANDOFF.md`, `lifter/pe_lifter.py`, `lifter/overrides.json`,
all files in `shims/`, `runtime/`, `android-shell/app/src/main/cpp/outlast_entry.cpp`.
Runtime evidence: `/sdcard/Outlast/{iat_trace.log,iat_trace_prev.log,app_events.log,exit_reason.txt}`
and `/sdcard/Download/{w.txt,w2.txt,w3.txt,w4.txt,w5.txt,why.txt,c2.txt,c3.txt,crash.txt,ev.txt,exit.txt}`.

I changed no source file. This report is the only new file.

## Verdict in one paragraph

The build gets through CRT init, UE3 names, configs, package loads and D3D9 device creation, and it
loads the main-menu map (`dlc_mainmenugame`). It does not reach a usable menu for two separate
reasons. (1) The newest run dies with SIGSEGV in the statically linked Wwise code at
`sub_140b60090+0x7d0`; the override that is supposed to skip that function is **not in
`lifter/overrides.json`**, so a rebuild will crash again. Just before the crash an indirect call
missed its target `0x140ab7276`, which is a case label of an in-function switch inside
`FUN_140ab6f20`. The lifter did not lift that switch, so the case body never ran and the caller
continued with bad state. (2) The previous run did not crash: the main thread (tid 1001) loops
forever waiting 100 ms at a time on auto-reset event `0x7685`, while the GFx thread (tid 1016)
waits forever on event `0x601e`. Both threads wait for a handshake that the other never sends.
Neither run had a visible picture, because every D3D9 draw call is still a no-op.

## What I could and could not check

Checked:
- Full read of the listed files.
- Log statistics: thread table, wait dumps, missed calls, shim hits, file-not-found lines,
  event creation and the SetEvent cap.
- Static disassembly of the three key guest regions: `0x140c541c0` (wait loop),
  `0x140c53b70` (set/queue path), `0x140ab6f20` (missed jump-table target) and
  `0x140b60090..0x140b60907` (crash site), plus `llvm-objdump --unwind-info` lookup.

Not checked:
- I did not build or run the APK. There is no NDK, `jni.h` or device runtime on this machine.
- I did not run the guest code. Every runtime claim below comes from the two logs.
- The log caps hide part of the story. `SetEvent` stops at 4000 lines at log line 17150, while the
  interesting event `0x7685` is created later at line 26529. So the logs cannot prove whether
  `0x7685` is ever set after that point.

---

## A. Direct blockers

### A1. The crash override for `0x140b60090` is missing from the repo (confidence: high)

**Where:** `lifter/overrides.json` (whole file, 9 entries, none is `0x140b60090`).
**Evidence:**
```
[CRASH] signal=11 fault_addr=0x3474044b0 pc=0x71f5ac2ee4
        (_Z20sub_0000000140b60090...E+0x7d0) lr=...(+0x778) last_api=KERNEL32.DLL!Sleep
```
`grep -rn 140b60090` finds only `build/olgame_symbols.json` (`FUN_140b60090`, size 1778).
`git log --all -S140b60090 -- lifter/overrides.json STUBS.md` returns nothing. The task brief
says the function is "now stubbed by an override". That is not true for this tree.
**What is wrong:** The crash site is the Wwise pool-grow path. It reads the global stream manager
`0x142022a80` (`m_pStreamMgr@IAkStreamMgr@AK`), computes `size*0x310`, and calls
`[streamMgr]->vtable+0x58/0x70`. `rcx` is garbage (`0x3474044b0` is not mapped), so `[rcx]` faults.
**Fix:** Add `"0x140b60090": {"rax": 0, "why": "Wwise pool grow crashes on bad StreamMgr; real fix: find why AK::StreamMgr is not created"}` to `lifter/overrides.json`, then rebuild. This only hides the bug. The real fix is to find why `m_pStreamMgr` is not a valid object (audio init was skipped or failed) and either initialise it or stop the audio path cleanly.
**Note:** The override will return 0 from a function that a caller may use as a buffer pointer. Check the two callers at `0x140b60183` (return value -> table lookup) and `0x140b60c30` before trusting it.

### A2. Unlifted in-function switch is the direct cause of the missed call and the crash (confidence: high)

**Where:** `lifter/pe_lifter.py:1234` (`switch_targets`), `lifter/pe_lifter.py:1093` (indirect `jmp` lifting).
**Evidence:**
```
[MISSED CALL] target=0x140ab7276 from=0x140b60183 rcx=0x120 rdx=0x140000000
```
- `0x140ab7276` has no `.pdata` unwind entry (`llvm-objdump --unwind-info | grep 140ab72` -> empty),
  so it is not a function start. It is inside `FUN_140ab6f20` (size 916, ends `0x140ab72b4`).
- Disassembly of `FUN_140ab6f20`:
  ```
  140ab6f48: lea  rdx, [rip - 0xab6f4f]   ; rdx = 0x140000000
  140ab6f52: mov  eax, dword ptr [rdx + 4*rax + 0xab82dc]   ; MSVC RVA jump table
  140ab6f59: add  rax, rdx
  140ab6f5c: jmp  rax
  ```
  `0x140ab7276` is one of that table's cases.
- `from=0x140b60183` is the return address of the direct `call 0x140ab6f20` at `0x140b6017e`, so the
  dispatch happened through a **tail jump** with no new return address. That matches `jmp rax`.
**What is wrong:** `lift_function` turns an indirect `jmp` into
`dispatch_indirect_call(target, ctx); return;`. The dispatch table only holds function starts, so a
case label inside the function always misses. On a miss `dispatch_indirect_call` only does
`rsp += 8` and returns. The case body never runs, the switch returns whatever was in `rax`, and the
caller (`0x140b60090`) continues with an invalid buffer/pool state. `switch_targets` did not add
these labels. Its heuristic (`mem.scale == 4`, `mem.base != 0`, `mem.disp >= 0x1000`, stop at the
first out-of-range entry) can miss a table whose first entries are default/out-of-order.
**Fix:** In `switch_targets`, do not `break` on the first out-of-range entry; accept any entry inside
`[start, end)` and stop after N bad entries. Also follow the `lea reg,[rip+X]` base when the table
base register is not the image base. As a safety net, when the indirect `jmp` target is inside the
same function, emit a compare chain against all known labels (`if (_t == 0x140ab7276) goto L_...;`)
before falling back to `dispatch_indirect_call`.

### A3. Main-thread stall: `0x7685` is never signalled by the other side of the handshake (confidence: medium-high)

**Where:** `shims/kernel32_shim.cpp:334` (`sync_wait`), `shims/kernel32_shim.cpp:477` (SetEvent log cap);
guest code `0x140c541c0`.
**Evidence (prev run):**
```
[CreateEvent] h=0x7685 tid=1001 ret=0x1400f9a67 unsignaled auto
[STALL] ... rcx=0x7685 rdx=0x64 ...
[WAITING] tid=1001 h0=0x7685 n=1 kind=Event signaled=0 ms=0x64 ret=0x1400f9aae
[THREADAPI] tid=1016 last_api=KERNEL32.DLL!WaitForSingleObject calls=160822 ... h0=0x601e
[THREADSTACK] tid=1016 ... +30:140047636 +120:140c54b14 +160:1400f9a67 ...
```
Static read of `0x140c541c0`:
- `[this+0x10]` is a 0/1 index into `[this]` and `[this+8]` (two buffer/event objects).
- It flips the index, calls `QueryPerformanceCounter`, then loops
  `while (slot->vtable+0x28(100ms) == 0) { 0x140287380(); }`.
- `0x140287380` is the lazy GFx system tick. So the main thread is a **UI/GFx buffer consumer**.
- `0x141ed27a0` counts passes and `0x141ffd0d0` sums the wait time, which confirms a spin-wait.
- The set/queue path is `0x140c53b70`: take the critical section at `[this+0x18]`, then
  `[this+8]->vtable+0x20(value)`. This is the producer side.
**What is wrong:** tid 1001 creates the pair `0x7684`/`0x7685` (both auto-reset) during
"Resetting level dlc_mainmenugame", then waits on `0x7685`. tid 1016 sits in the same class
(return address `0x140c54b14` on its stack) and waits forever on `0x601e`. tid 1001 set `0x601e`
only 3 times at startup (visible in the early SETEVENT lines) and then stopped setting it because
it is blocked. This is a circular handshake: main waits for a GFx buffer, GFx waits for a main-thread
"go" event.
**Who should signal `0x7685`:** the producer that runs the set path `0x140c53b70/vtable+0x20`.
The only live thread seen executing that class is tid 1022 (stack frames `0x140c53001` and
`0x140c53bce` in the stall dumps). It is busy in GFx (`0x1408d...`) and calls `memset` ~1.5M times,
which suggests it is looping in a render/reset path and never reaches the set. tid 1016 is the other
candidate. tid 1018 only pumps Win32 messages and cannot signal this event.
**Caveat:** the SETEVENT log stopped at 4000 lines (line 17150), before `0x7685` was created, so the
logs cannot prove whether a late set happens. They do prove it is never *consumed*: every dump shows
`signaled=0` and the same wait loop for ~77 s.
**Fix:**
1. Log the setter entry `0x140c53b70` (caller tid and value), not only `SetEvent`.
2. Raise the `SetEvent` cap or only log handles >= `0x7600`.
3. Add a temporary override or hook that makes `0x601e` sticky, and see whether tid 1016 then
   produces the buffer and sets `0x7685`. That one experiment tells you which thread is the signaller.

---

## B. Functional gaps that prevent a usable menu

### B1. Every D3D9 draw and state call is a no-op, so the menu is black (confidence: high)

**Where:** `shims/graphics_vulkan_shim.cpp:1107-1135` (device vtable) and `1290-1380`
(`D3DCompile`, `D3DXCompileShader`, `D3DXReflect` all return failure).
**Evidence:** `[D3D9.Present] image=0 clear=0x00000000` only; the backend clears the swapchain and
nothing else (`shims/dxvk_adreno_backend.cpp:658-790`). `SetTexture`/`SetRenderState`/
`DrawPrimitive`/`DrawIndexedPrimitive`/`SetStreamSource` fall through to `stub_s_ok`
(`methods[81..84]`, `100`, `104` are not assigned), so the guest gets `S_OK` but no geometry is
submitted.
**What is wrong:** The engine can believe the frame was drawn, while the screen is a clear colour.
GFx (the menu) draws through the same device, so the menu is invisible even if its logic runs.
**Fix:** This is the planned D3D9->Vulkan work. Stage 1: at least honour `Clear` (already done) and
`Present` (done). Stage 2: buffer the vertex/index data from `Lock`/`Unlock` and replay
`DrawPrimitiveUP`/`DrawIndexedPrimitiveUP` as a Vulkan draw with a trivial shader. Stage 3: shader
translation. Until stage 2 exists, do not expect a picture.

### B2. Real C++ exceptions still abort the process (confidence: high)

**Where:** `shims/msvcr100_shim.cpp:183-207` (`_CxxThrowException` logs and calls `std::abort()`);
`shims/eh_unwind.cpp` is compiled but not called from the throw path.
**Evidence:** `STUBS.md` sections "2026-12-12 (13:30)" and "EH phase 1b"; `overrides.json` has 8
entries that exist only to avoid throws.
**What is wrong:** Every new throw site stops the game instantly. The remaining overrides prove that
UE3 throws on routine "object not found" paths.
**Fix:** Finish the EH phase 2 plan: emit catch funclets, a host `try/catch` in lifted functions,
and call `run_unwind_actions` before the catch lookup. Until then, add an override for each new
throw site as it appears.

### B3. The `lock` prefix is dropped, so all atomics are plain loads/stores (confidence: high)

**Where:** `lifter/pe_lifter.py:637-639` (`if mnem.startswith("lock "): mnem = mnem[5:]`).
**Evidence:** guest code uses `lock inc`, `lock xadd`, `lock cmpxchg` for refcounts and spinlocks;
20 guest threads exist in the logs; `STUBS.md` P0 row says the same.
**What is wrong:** With real threads, non-atomic refcounts and spinlocks can lose updates and hang
or corrupt memory. The prev log shows ~158k `TryEnterCriticalSection`/`LeaveCriticalSection` calls
per heartbeat, so locking is hot.
**Fix:** Lift `lock`-prefixed `add/sub/inc/dec/xadd/xchg/cmpxchg/and/or/xor` with
`std::atomic_ref` on the memory operand (guest memory is normal host memory). Keep the plain form
for non-locked instructions.

### B4. Steam, XInput and several kernel32 lookups are unshimmed; two shim files are dead code (confidence: high)

**Where:**
- `shims/steam_api64_shim.cpp` has no `register_shim` and no caller anywhere. `register_steam...`
  does not exist in `outlast_entry.cpp`.
- `shims/xinput1_3_shim.cpp` has the same problem. `XInputGetState`/`XInputSetState` are defined
  but never registered, and no ordinal handlers exist.
- `shims/kernel32_shim.cpp:1440` (`GetProcAddress`) only resolves `PHYSXLOADER64.DLL`.
**Evidence:**
```
[MISSING - UNSHIMMED] #99  STEAM_API64.DLL!SteamAPI_RestartAppIfNecessary
[MISSING - UNSHIMMED] #100 STEAM_API64.DLL!SteamAPI_Init
[MISSING - UNSHIMMED] #199 XINPUT1_3.DLL!Ordinal_2 (rcx=0x0, rdx=0x71e9b95890)
[MISSING - UNSHIMMED] #200 XINPUT1_3.DLL!Ordinal_3
[GetProcAddress] InitializeCriticalSectionAndSpinCount (other module)   <- returns NULL
```
**What is wrong:**
- Steam: the game logs "Steamworks is disabled" only because the unshimmed default returns 0.
  The 64-slot dummy vtable in `steam_api64_shim.cpp` would be wrong if it were registered:
  `SteamAPI_Init` returns 1 (success), after which the game calls interface methods.
- XInput: the touch/gamepad path `Game_OnInputEvent` -> `xinput::update_gamepad_state`
  (`outlast_entry.cpp:1382`) writes `current_pad`, but no shim ever reads it. Controller state and
  vibration do nothing.
- `GetProcAddress` for kernel32/user32/d3d9 always returns NULL. If a caller does not check, it
  calls NULL.
**Fix:**
- Add `register_shim("STEAM_API64.DLL", "SteamAPI_Init", ...)` that returns 0 (Steam disabled),
  and do not register the interface getters until they are real. Or delete the dead file.
- Add `register_shim` calls for the xinput ordinals the game imports (`Ordinal_1..3`) and map them
  to the existing functions. Then `XInputGetState` reads `current_pad`.
- Let `GetProcAddress` fall back to `lookup_shim(module, name)` for the modules that `LoadLibraryW`
  already resolves, and return a registered stub for unknown names instead of NULL where it is safe.

### B5. Path translation does not normalise `..`, so real files are reported missing (confidence: high)

**Where:** `shims/kernel32_shim.cpp:189-211` (`utf16_to_posix_path`).
**Evidence:**
```
[FileNotFound] CreateFileW /sdcard/Outlast/OLGame/Config/../../Engine/Shaders/Binaries/Common.bin
```
`/sdcard/Outlast/Engine/Shaders/Binaries` exists (`ls` confirms it). The shim strips only *leading*
`../`, not inner `..`, so every path that starts from the config dir and climbs to `Engine/` or
`Binaries/` fails.
**What it breaks:** user configs (`DefaultEngine.ini`, `DefaultInput.ini`), the log file
(`OLGame/Logs/Launch.log`), `EpicInternal.txt`, all shader source `.bin` files, splash bitmaps.
The InputAliases parse errors in the log are consistent with this.
**Fix:** Collapse the path before prefixing the asset root: split on `/`, drop empty and `.`,
pop on `..`. Do not let it climb above the asset root. Then re-check the `[FileNotFound]` list.

### B6. The Win32 message path is a stub, so the hook thread spins and no input arrives (confidence: high)

**Where:** `shims/user32_shim.cpp:79` (`GetMessageW`), `shims/user32_shim.cpp:170-205`
(`kZeroSyms`: `PostMessageW`, `PostThreadMessageW`, `SetWindowsHookExW`, `SendInput`,
`CallNextHookEx`, `GetKeyState`, `ToUnicodeEx` all return 0).
**Evidence:** `STUBS.md` section "Main thread wait on event 0x7685" and
`[THREADAPI] tid=1018 last_api=USER32.DLL!GetMessageW calls=9679 idle_ms=1`.
**What is wrong:** `GetMessageW` always returns 1 with `WM_NULL` after 4 ms. `PostMessageW` never
queues anything, so the `WM_USER 0x400` message that installs the keyboard hook never arrives.
tid 1018 spins forever (4 ms per call). Keyboard/mouse input from the message loop is dead.
**Fix:** Implement a small thread-safe `MSG` queue. `PostMessageW`/`PostThreadMessageW` append,
`GetMessageW` blocks on a condition variable, `PeekMessageW` drains, and `DispatchMessageW` calls
`CallWindowProcW`. At minimum, post `WM_USER 0x400` when the hook thread expects it.

### B7. Synchronisation primitives have three semantic gaps that can hide or cause hangs (confidence: medium)

**Where:** `shims/kernel32_shim.cpp:334-373` and `477-505`.
1. **Unknown handles are treated as signalled** (`if (it == g_sync.end()) hit = i;`, line 357).
   `WaitForSingleObject(NULL, ...)` therefore returns `WAIT_OBJECT_0`. This hides every invalid
   handle and makes `OpenEventW` failures look like success.
2. **`PulseEvent` sets and then immediately resets** (line 501-505) under two separate lock
   acquisitions. No waiter can consume the pulse. If UE3 or Scaleform uses `PulseEvent` for a
   wake-up, this is a lost wake-up and a hang.
3. **`OpenEventW` always fails** (line 655). Named events are never shared, so the second user of
   a named event gets NULL and, by point 1, "succeeds" on every wait.
**Evidence:** `sync_wait` comment at line 333; no `OpenEvent` success anywhere in the logs;
`0x7685`/`0x601e` show the effect of a handshake going wrong.
**Fix:** Return `WAIT_FAILED` (`0xFFFFFFFF`) for an unknown handle. Implement `PulseEvent` by
setting the event manual-style, waking waiters, and resetting only after the last waiter has
acquired it (or by broadcasting a "pulse count"). Implement a named-event map in `sync_create`
and `OpenEventW`.

---

## C. Correctness bugs in the shims (ordered by risk)

### C1. D3D9 `GetAdapterIdentifier` writes to the wrong register (confidence: high)

**Where:** `shims/graphics_vulkan_shim.cpp:151-168`.
**What is wrong:** `IDirect3D9::GetAdapterIdentifier(Adapter, Flags, pIdentifier)` takes
`rcx=Adapter, rdx=Flags, r8=pIdentifier`. The code checks and writes `ctx->r9`. It never writes the
real output buffer, and it writes 1104 bytes to whatever `r9` holds.
**Fix:** Use `ctx->r8` for `pIdentifier`, and return `D3DERR_INVALIDCALL` when it is null.
This method is not frequent, but a bad write at an attacker-controlled address can crash.

### C2. D3D9 `CheckDeviceMultiSampleType` reads the wrong stack slots (confidence: high)

**Where:** `shims/graphics_vulkan_shim.cpp:123-133`.
**What is wrong:** The 5th argument (`MultiSampleType`) is at `[rsp+0x28]` and the 6th
(`pQualityLevels`) at `[rsp+0x30]`. The code reads `[rsp+0x30]` and `[rsp+0x38]`. It therefore
treats the quality pointer as the sample type (usually > 1, so it returns
`D3DERR_NOTAVAILABLE`) and, if it ever passed that check, would write 4 bytes through a garbage
pointer.
**Fix:** Read `[rsp+0x28]` and `[rsp+0x30]`. Return `S_OK` with `*pQualityLevels = 0` for
`MultiSampleType <= 1` (no MSAA).

### C3. D3D9 `EnumAdapterModes` treats `pMode` as the mode index (confidence: high)

**Where:** `shims/graphics_vulkan_shim.cpp:136-148`.
**What is wrong:** `(adapter, format, modeIndex, pMode)`: `r9` is the output pointer. The code
returns `D3DERR_INVALIDCALL` whenever `r9 != 0`, and reads the out pointer from `[rsp+0x28]`
(which is not an argument at all).
**Fix:** Compare `ctx->r8` (mode index) with 0; write the mode through `ctx->r9`.

### C4. `CheckDeviceFormat` trace prints shifted arguments (confidence: high, cosmetic)

**Where:** `shims/graphics_vulkan_shim.cpp:110-121`.
**What is wrong:** `usage` is `r9`, `resType` and `checkFmt` are `[rsp+0x28]`/`[rsp+0x30]`.
The code logs `[rsp+0x28]`, `[rsp+0x30]`, `[rsp+0x38]`. The trace is wrong by one slot. This only
misleads debugging.
**Fix:** Log `ctx->r9`, `[rsp+0x28]`, `[rsp+0x30]`.

### C5. `SystemTimeToFileTime` converts the wrong time and corrupts its input (confidence: high)

**Where:** `shims/kernel32_shim.cpp:1970-1973`.
**What is wrong:** It calls `GetSystemTimeAsFileTime(ctx)`, which writes 8 bytes to `ctx->rcx`
(the *input* `SYSTEMTIME*`), and returns 1. It ignores `ctx->rdx` (the output `FILETIME*`).
**Fix:** Read the `SYSTEMTIME` at `rcx`, convert to 100 ns since 1601, write to `rdx`.

### C6. `_vsnprintf` / `_vsnwprintf` pass a value where a `va_list` pointer is required (confidence: high)

**Where:** `shims/msvcr100_shim.cpp:909-926`.
**What is wrong:** `format_win64_va(fmt, false, ctx->r9)` treats `r9` as the address of the argument
area and does `mem_read(r9 + i*8)`. For `_vsnprintf(buf, count, fmt, ...)`, `r9` is the *first
vararg value*, not a pointer. Formatting therefore reads memory at that value. If the first vararg
is small, this dereferences a near-null address.
**Fix:** Build a `Win64VarArgCursor` that starts at `r9` and continues on the stack (the new
`win64_vararg_detail::Win64VarArgCursor` already does this) and use it for the non-`_s` variants
too. The `_s` variants with `fmt` in `r9` and args at `[rsp+0x28]` are already correct.

### C7. `CreateThread` uses a 2 MiB guest stack with no guard page (confidence: medium)

**Where:** `shims/kernel32_shim.cpp:1677-1760`.
**What is wrong:** Every guest thread gets `kStackSz = 2 MiB`, `mmap` with no `PROT_NONE` guard,
and no check of the guest's requested stack size. UE3's render/audio paths can recurse deeply.
A stack overflow becomes an ordinary SIGSEGV, and the crash handler cannot tell it from a bad
pointer.
**Fix:** Honour `ctx->rdx` (dwStackSize) with a minimum of 1 MiB and a maximum of 8 MiB, add a
guard page, and name the thread TEB/stack in the crash report.

### C8. `SuspendThread` does nothing (confidence: medium)

**Where:** `shims/kernel32_shim.cpp:660`.
**What is wrong:** It returns 0 and never suspends. Async loading and the "suspend render thread
during level reset" path will not behave as on Windows. `ResumeThread` only clears the
create-suspended flag, so there is no way to pause a running thread.
**Fix:** Use a per-thread condition variable and a suspend counter; make `ResumeThread` wait for
the resume. If full suspension is too hard, log every call with the guest return address so the
affected path is visible.

### C9. `VirtualAlloc` ignores the requested address for `MEM_RESERVE` (confidence: medium)

**Where:** `shims/kernel32_shim.cpp:979-1016`.
**What is wrong:** A reserve with `addr != 0` still `mmap`s anywhere and returns a different
address. Windows guarantees the requested address when it is free. Guest code that stores the
requested VA (e.g. a heap that assumes contiguity) breaks.
**Fix:** Use `mmap(addr, ..., MAP_FIXED_NOREPLACE)` when `addr != 0`; fall back to the current
behaviour only if that fails. Also accept `MEM_RELEASE` with size 0 (currently a leak, line 1019).

### C10. `WideCharToMultiByte`/`MultiByteToWideChar` replace every non-ASCII code unit with `?` (confidence: medium)

**Where:** `shims/kernel32_shim.cpp:1855-1920`.
**What is wrong:** Path and string conversions destroy non-ASCII names. The game's save dir and
some localised config values can contain them.
**Fix:** Use a real UTF-16/UTF-8 conversion (the `win64` helpers already exist) with the correct
`CP_UTF8`/`CP_ACP` handling.

### C11. `FindFirstFileW` writes only the low byte of each UTF-16 name character (confidence: medium, cosmetic)

**Where:** `shims/kernel32_shim.cpp:1430-1450` (`fill_find_data_w`).
**What is wrong:** `static_cast<uint8_t>(name[i])` truncates. Non-ASCII file names in
`WIN32_FIND_DATAW` become garbage.
**Fix:** `mem_write<uint16_t>(..., static_cast<uint8_t>(name[i]))` should be a full UTF-8 to UTF-16
conversion of each name.

### C12. `GetTempPathW` returns `C:\Temp\` and the shim maps it under the asset root (confidence: low)

**Where:** `shims/kernel32_shim.cpp:911-921`.
**What is wrong:** `C:\Temp\` becomes `<asset_root>/Temp/`, which may not exist or be writable on
modern Android (`/sdcard` via SAF). UE3 writes crash dumps and temp files there.
**Fix:** Point it at the app's internal cache dir and create it.

---

## D. Thread-safety races

### D1. Two Vulkan present paths, only one is locked (confidence: high)

**Where:** `shims/graphics_vulkan_shim.cpp:1384-1392` (`gdi_SwapBuffers`) and
`shims/dxvk_adreno_backend.cpp:778-786` (`present_next`).
**What is wrong:** `present_next()` takes `present_mu_`, but `gdi_SwapBuffers` calls
`begin_frame()`/`present_frame()` directly without it. `Game_TickFrame`
(`outlast_entry.cpp:1275`) also calls `begin_frame`/`present_frame` without the mutex. If the
render thread presents through D3D9 and the tick thread presents through GDI at the same time,
`frame_slot_`, `timeline_value_`, `swapchain_images_` and command buffers race. The last commit
(9086568) fixed only the D3D9 path.
**Fix:** Make `begin_frame`/`present_frame` private under `present_mu_`, or add the same lock to
`gdi_SwapBuffers` and `Game_TickFrame`. Also use one acquire per frame, not two.

### D2. `com_add_ref`/`com_release` are non-atomic (confidence: high)

**Where:** `shims/graphics_vulkan_shim.cpp:88-99`.
**What is wrong:** Plain `++`/`--` on `ref_count` from multiple guest threads. D3D9 resources are
created on the game thread and released on the render thread. Lost releases leak; lost adds free
an object still in use.
**Fix:** `std::atomic<uint32_t>` and `fetch_add`/`fetch_sub`.

### D3. The assert probe swaps process-wide SIGSEGV handlers from multiple threads (confidence: medium)

**Where:** `android-shell/app/src/main/cpp/outlast_entry.cpp:1007-1029`.
**What is wrong:** `safe_guest_read` installs `probe_fault_handler` for SIGSEGV/SIGBUS, sets a
`thread_local` jump buffer, then restores the old handler. Two guest threads can do this at the
same time. A fault on another thread during the window goes to `probe_fault_handler` with
`g_probe_active == 0` and calls `_exit(128 + sig)` — a silent process kill.
**Fix:** Serialise the probe with a global mutex, or use a per-thread guard page/probe instead of
swapping handlers. Also make `probe_fault_handler` check the faulting thread explicitly.

### D4. The stall detector reads the main thread's live `CPUContext` without synchronisation, and after WinMain returns (confidence: medium)

**Where:** `outlast_entry.cpp:1245-1255` (store `&ctx`), `1315-1360` (tick thread reads it).
**What is wrong:** `ctx` is a stack local of the game thread. The tick thread reads registers while
the game thread writes them (data race, torn 64-bit values on some cores), and `g_main_ctx` is never
cleared when WinMain returns, so the tick thread can dereference a dead stack frame.
**Fix:** Store a copy under a mutex/atomic snapshot that the guest thread updates at safe points,
or clear `g_main_ctx` at the end of the lambda. This only affects diagnostics, but a crash in the
crash reporter is expensive.

### D5. `g_iat_names` is read by heartbeats while IAT patching writes it (confidence: low)

**Where:** `outlast_entry.cpp:810-905` and `1310-1350`.
**What is wrong:** The table is patched on the game thread before WinMain, but the heartbeat runs
on the tick thread from `Game_Init`. In practice the patch finishes first; the ordering is by
startup accident, not by a barrier.
**Fix:** Publish the table with a release store of a `ready` flag after patching, and check it in
the tick thread.

---

## E. Lifter instruction gaps (beyond A2)

The unlifted instructions are emitted as a comment and do nothing. Each one below is a silent
wrong result, not an error.

| Area | Where | Impact | Confidence |
|---|---|---|---|
| `lock` prefix dropped | `pe_lifter.py:637` | Non-atomic refcounts/spinlocks with 20 threads (see B3) | high |
| x87 (`fld/fstp/fadd/fistp/...`) unlifted | no handler in `lift_function` | Wrong float maths on any path that uses x87. UE3 x64 is mostly SSE, so rare | medium |
| `cpuid` unlifted | no handler | A lifted `cpuid` leaves registers unchanged; feature detection takes the wrong branch | medium |
| `rcl`/`rcr` unlifted | only `rol`/`ror` are handled (`pe_lifter.py:849`) | Wrong carry/rotate result in bit-twiddling code (crypto/hash) | medium |
| non-`rep` string ops (`lodsb`, `scasb`, `cmpsb`, `stosb`) unlifted | only `rep ...` and `repe/repne scas/cmps` are handled (`pe_lifter.py:1050-1085`) | Inline byte loops do nothing; the game reads stale registers | medium |
| `imul r,r` does not set CF/OF | `pe_lifter.py:892-910` | Overflow checks read stale flags. Rare in practice | low |
| `div/idiv` by zero silently skips | `pe_lifter.py:913-929` | Windows would raise `EXCEPTION_INT_DIVIDE_BY_ZERO`; we continue with stale rax/rdx, which can turn into a wild pointer | low |
| `jmp`/`jcc` to a known function does not set `ctx->rip` | `pe_lifter.py:1066-1094` | Diagnostics (`RtlCaptureContext`, crash stacks) show stale RIP. Control flow is correct because of the C++ call model | low |
| `ret` does not set `ctx->rip` | `pe_lifter.py:694-701` | Same as above; the return address is only a stack word | low |

---

## F. Log-only findings (no code change yet)

1. **The SetEvent diagnostics are capped too low.** `trace_set_event` stops at 4000 lines
   (`kernel32_shim.cpp:477`). It hit the cap at log line 17150, while the stall starts at 28005 and
   `0x7685` is created at 26529. The one question the diagnostic was added for cannot be answered.
   Fix: cap per handle only, and never cap handles >= 0x7600.
2. **`[BUSY]` proves the guest thread is not the busy one.** `last_api=memset` with `fps=174437`
   means the host tick thread is fast, but `total_iat_calls` barely moves. The guest is spinning
   inside lifted code (GFx), not inside a shim. Do not read the high fps as game progress.
3. **`[MISSED CALL] target=0x0` clusters** at `0x140bf7dc2/de2/e0e/e28`, `0x140bfc474`,
   `0x140b2ae90/ed4/ef`, `0x1411c...` are the same D3D9-null-object pattern that `STUBS.md`
   already lists. They are lower priority than A2 because the run now reaches the device and the
   menu map, but a null vtable call is still a latent crash. Check the object pointers at
   `0x140bf7dc2` first.
4. **The InputAliases parse errors** (`"Missing closing parenthesis"`) correlate with the
   `[FileNotFound]` user-config paths from B5. Fix B5 and re-run before chasing a CRT string bug.
5. **`tid=1022` is the only thread that shows the `0x140c53xxx` class on its stack**, and it is
   busy in GFx with 1.5M `memset` calls. It is the best candidate for the producer of `0x7685`.
6. **`tid=1017` made 7.98M `QueryPerformanceCounter` calls.** That is a busy-wait, not a block.
   It does not hold the menu back by itself, but it burns a core and hides the render work.
7. **`exit_reason.txt` says reason=10 (USER_REQUESTED) and `app_events.log` shows
   onCreate/onPause/surfaceDestroyed.** The latest process ended because the user closed it, not
   because of a native crash, so the current crash log is from the run before. Use the timestamps
   when you compare runs.

---

## G. Answers to the specific questions in the brief

**Which thread or API should signal event `0x7685`?**
It is an auto-reset event created by the main thread (tid 1001) when the level resets, and it is
waited on by the GFx buffer consumer at `0x140c5431c` (slot `vtable+0x28`, 100 ms). The set path is
`0x140c53b70`, which takes the critical section at `[this+0x18]` and calls `[this+8]->vtable+0x20`.
The producer is therefore whoever calls that set path on the same buffer object. The live
candidates are tid 1016 (GFx thread, stuck on `0x601e`) and tid 1022 (the only thread whose stack
shows the class, busy in GFx). tid 1018 cannot set it: it only pumps Win32 messages. My best answer
is: **tid 1016 (GFx/Scaleform) should signal it, and the missing signal is the other half of the
`0x601e` handshake.** Confidence: medium. The experiment in A3 will confirm it.

**Which functions are missing or wrong enough to stop the menu?**
The override gap (A1), the unlifted switch (A2), the stall handshake (A3), real C++ EH (B2) and
the absent draw path (B1).

**Is the crash in `sub_140b60090` a lifter bug?**
Partly. The function itself is lifted. The *call* that should have produced its input
(`0x140ab6f20` -> case `0x140ab7276`) was dropped by the unlifted switch at `0x140ab6f5c`. So the
crash is the visible result of A2 plus missing audio initialisation (A1).

**Was the "now stubbed by an override" claim true?**
No, for this tree. `lifter/overrides.json` has no `0x140b60090` entry, and no branch contains one.

---

## H. Top-10 priority list

1. **Add the `0x140b60090` override** to `lifter/overrides.json` (A1). It is the current crash and
   it costs one line. This only buys a run; do 2 next.
2. **Fix the unlifted in-function switch** in `switch_targets`/indirect-`jmp` lifting (A2), so
   `0x140ab7276` and similar case labels run their bodies. This is the root cause of the missed call
   and the bad state before the Wwise crash.
3. **Break the `0x601e`/`0x7685` handshake deadlock** (A3): log the setter, raise the SetEvent cap
   for handles >= 0x7600, and test making `0x601e` sticky. Find who must set `0x7685`.
4. **Implement real C++ exception handling** (B2) or keep adding targeted overrides. Every new
   throw is a hard stop.
5. **Make `lock` atomic** (B3). With 20 guest threads, non-atomic refcounts and spinlocks will
   produce random hangs and corruption that look like unrelated bugs.
6. **Fix the D3D9 argument registers/stack slots** in `GetAdapterIdentifier`,
   `CheckDeviceMultiSampleType`, `EnumAdapterModes` (C1-C3). These are cheap, and two of them can
   write through a garbage pointer.
7. **Register the XInput shims and wire the touch state** (B4). This costs almost nothing and turns
   the existing `Game_OnInputEvent` path into real input. Keep Steam disabled, not "successful".
8. **Normalise guest paths** (B5). Without it, user configs, the log file, saves and shader sources
   are silently missing, and the InputAliases bug will keep looking like a CRT bug.
9. **Implement the message queue** (B6) so tid 1018 stops spinning and the keyboard hook can install.
10. **Fix the sync semantics** (B7): unknown handle = `WAIT_FAILED`, real `PulseEvent`, named
    `OpenEventW`. Then fix the two present paths (D1) and the COM refcounts (D2).

Do 1 and 2 together, then rebuild and run once. If the crash is gone, the stall from A3 is the next
blocker. Do 3 before 4-10, because it is the difference between "waits forever" and "reaches the
menu".

---

## I. Exact commands used for the static checks

```
llvm-objdump -d --x86-asm-syntax=intel --start-address=0x140c53a80 --stop-address=0x140c54360 binaries/OLGame.exe
llvm-objdump -d --x86-asm-syntax=intel --start-address=0x140ab6f20 --stop-address=0x140ab72c0 binaries/OLGame.exe
llvm-objdump -d --x86-asm-syntax=intel --start-address=0x140b60090 --stop-address=0x140b60940 binaries/OLGame.exe
llvm-objdump --unwind-info binaries/OLGame.exe | grep -i 140ab72     # no entry -> not a function start
grep -c SETEVENT /sdcard/Outlast/iat_trace_prev.log                  # 4000 (cap hit at line 17150)
grep -n 7685 /sdcard/Outlast/iat_trace_prev.log                      # create at 26529, wait at 28005+
grep -c 'MISSED CALL' /sdcard/Outlast/iat_trace_prev.log             # 96
```
