# STUBS.md: things that are faked and must be replaced

Rule: every time a shim is a stub (returns a fixed value, does nothing, or fakes an object), add it here with
what breaks later. Mark each stub in code with `// STUB(see STUBS.md)`. Log every stub hit once (`[STUB HIT] name`)
so a run shows which stubs the game really used. Replace in the order of the "Priority" column.

Priority: P0 = will cause wrong behaviour or hangs soon, P1 = needed for playable, P2 = polish.

| Priority | What | Where | Why it is faked | What breaks / how to fix |
|---|---|---|---|---|
| P0 | Sync objects: Create/Set/Reset Event, Mutex, Semaphore, WaitForSingleObject/MultipleObjects, Enter/Leave/TryEnter CriticalSection (return fixed values) | shims/kernel32_shim.cpp | Game was single threaded at first | Threads now exist (CreateThread). Fake waits return instantly: ~41M WaitForSingleObject calls spin in the log, and no real locking. Implement with std::mutex / condition_variable / counters, real handles. Check whether a later register_shim overrides these. |
| P0 | `lock` prefixed instructions lifted as plain (non-atomic) ops | lifter/pe_lifter.py | Quick fix to stop skipping them | Data races with threads (Interlocked*, refcounts). Lift as std::atomic ops. |
| P1 | PhysX: fake NxCreatePhysicsSDK and NxGetCookingLib, one dummy object, vtable of 64 methods returning 0 | shims/kernel32_shim.cpp | PhysX DLLs not lifted yet | No collision or ragdolls; levels will break. Real fix: lift PhysXLoader64/PhysXCore64/PhysXCooking64/PhysXExtensions64/NxCharacter64 (needs multi-module lifting). Skip PhysXDevice64 and APEX at first. |
| P1 | Direct3D9: placeholder device/vtable, caps report SM3.0 | shims/graphics_vulkan_shim.cpp | No renderer yet | Nothing draws. Replace with DXVK d3d9 (Turnip on Adreno if supported). |
| P1 | D3DCompile / D3DX shader compile functions fail or stub | graphics_vulkan_shim.cpp | No on-device compiler | Game needs shaders: pre-compile or use DXVK's path. |
| P1 | DirectInput8Create stub, XInput | shims/win32_misc / xinput1_3 | No input mapping yet | No controls: map Android touch/gamepad to XInput. |
| P1 | Audio: X3DAudio, XAPOFX, libvorbisfile (ov_* return 0 / -1), Bink | shims/media_audio_shim.cpp | No audio backend | No sound or music, no video playback: implement with real libvorbis + OpenAL/Oboe. |
| P1 | Steam API (SteamAPI_Init etc.) | shims/steam_api64_shim.cpp | Offline | Check achievements / DRM checks do not block start. |
| P1 | Network (WS2_32, WSAStartup fails, IPHLPAPI) | shims/network_offline_shim.cpp | Offline game | Game logs a socket init failure; fine unless it aborts. |
| P2 | SHGetFolderPathW, CommandLineToArgvW return 0 | shims/win32_misc_shim.cpp | Paths faked | Saves / My Documents path may be wrong. Map to app files dir. |
| P2 | Version/OS calls (VerifyVersionInfoW, GetVersionExW), PSAPI memory info, timeBeginPeriod, SetThreadPriority/IdealProcessor | kernel32/win32_misc | Not needed to boot | CPU core mapping hints are ignored: later, map to real sched_setaffinity (see HANDOFF.md perf plan). |
| P2 | MSVCP100 std error helpers stubbed (`_Xlength_error` etc.) | shims/msvcr100_shim.cpp | Rare paths | Should abort/log instead of returning. |
| P2 | FormatMessageW, SetStdHandle, ReportFault, FindResourceW | kernel32/user32 | Not needed to boot | Minor error text missing. |

## Open instruction gaps (lifter)
Large groups of SSE (mulps, shufps, addps, ...) were reported as unlifted. Re-run the "Report unlifted instructions" step in Phase 5 and keep the counts here:
- (fill in after each lifter change)

## Update 2026-12-12
- DONE (real now): Events, Mutexes, Semaphores, WaitForSingleObject/Multiple, CriticalSections, thread handles, per-thread GetCurrentThreadId, WriteFile.
- NEW stubs: PHYSXEXTENSIONS64.DLL!NxCreateExtension (returns 0). `_CxxThrowException` now logs and aborts (real C++ unwinding still TODO, P0 for later).
- New diagnostics: `[FileNotFound]` lines show which file or path failed to open (first 60).
- D3D9 (placeholder): IDirect3D9 now answers adapter/format/caps queries (everything "supported", MSAA off); all unimplemented D3D9 and device methods return S_OK. Real rendering still TODO (DXVK/Turnip). CheckDeviceFormat requests are traced as `[D3D9.CheckDeviceFormat]`.
- OpenEventW: always "not found". KNOWN BUG to chase: UE3 ini parsing of InputAliases / ConfiguredAxisEmulationDefinitions fails ("Missing closing parenthesis", strings run together). Probably a CRT shim (wcsncpy/wcschr/etc.) or lifter bug. Not blocking the menu, but breaks input mapping.

## 2026-12-13: C++ exception handling, phase 2 (`--eh`)
What exists now:
- Phase 1 (`shims/eh_unwind.{h,cpp}`, merged earlier): `.pdata` binary search, virtual unwind, `find_cxx_catch` (FuncInfo try map + handler types, type-name match), collect and run destructor funclets. OLGame.exe: 92,098 `.pdata` entries, 20,704 FuncInfos, all magic 0x19930522 with the *old* (uncompressed) try/ip/unwind maps, 20 functions own a catch funclet, 59k distinct destructor funclets.
- Phase 2, lifter: `python3 lifter/pe_lifter.py --eh`. For each function that owns a catch funclet it wraps the body in a host `try` / `catch (outlast::GuestException&)`. The catch accepts only its own funclet (address compare), runs it with `eh_run_catch`, then `goto`s to the resume address the funclet returned in rax (a `switch` of resume labels sits inside the same try, so the jump is legal C++). 20 functions change; 15 have a resume address, 5 rethrow.
- Phase 2, runtime (`runtime/guest_exception.{h,cpp}`): `RaiseException` (code 0xE06D7363) and `_CxxThrowException` call `raise_guest_exception`, which walks the frames, runs the unwind actions, restores `ctx` to the catching frame and throws `GuestException` through the lifted frames. `g_func_table.dispatch` is no longer `noexcept`, so a throw can cross it.
- Test: `tools/eh_throw_test/eh_throw_test.cpp` (synthetic 3-frame image, dtor in the middle frame, catch in the outer one, plus a no-catch case). 13/13 checks pass on the host. It mirrors the generated shape, so it also proves the gotos compile.

How to enable (both steps are needed; default stays exactly as today):
1. Lift with `--eh`.
2. Add `-DOUTLAST_GUEST_EH=1` to `CXXFLAGS_O2` in `.github/workflows/phase5-apk-build.yml` (and phase3 if used). Without it `raise_guest_exception` returns false and the shims keep the old behaviour: log and abort.

What is missing / limits:
- Never run on a device yet. The 20 changed functions and all 20 lifted funclets compile with `-Wall -Wextra -Werror`, nothing more.
- `catch` object: we store the exception *pointer* in the frame slot named by `dispCatchObj` and pass that slot in rcx, like `_CxxFrameHandler3`. Copy/reference semantics inside the funclet are untested.
- A funclet that is not in the lifted function table is skipped silently (Phase 1) or logged (`[EH] catch funclet is not a lifted function`).
- Destructors in a frame run with that frame's rsp minus 8 (sentinel return address); the register state used is `regs_at_frame` from Phase 1, which is the throw site's state, not per-action.
- A throw inside a shim (native frame with C++ objects) unwinds host frames too; nothing in the shims expects that.
- `lifter/overrides.json` still skips the PlatformInterface getters that throw. They can be tried again once --eh is on a device, but do not remove them blind.

## TODO / known issues (kept up to date, newest first)
Status as of 2026-12-12: game boots, loads configs and packages, survives for minutes. Blocked at `Failed to find object 'Class None'` (likely fixed by the jump-table fix, unverified).

| # | Issue | Priority | Notes |
|---|---|---|---|
| 1 | Verify jump-table fix (723-case switch at 0x140b60c60) removed the ~50 MISSED CALLs and the `Class None` error | P0 | next log |
| 2 | Real C++ exceptions: phase 2 is written (`--eh` + `-DOUTLAST_GUEST_EH=1`), not yet enabled or run on a device | P0 | see the 2026-12-13 section; enable it, then try removing the overrides.json getters |
| 3 | MISSED CALLs at host-looking addresses 0x77beb5c000, 0x77c1600000 and target 0x0 | P0 | bad object pointer from a COM/D3D9 call? find the caller |
| 4 | D3D9 is a placeholder (device methods return S_OK; nothing is drawn) | P0 for the menu picture | write our own D3D9 on Vulkan: device, textures, buffers, state, draw. Stage 1 = clear colour, stage 2 = textures, stage 3 = shader translator |
| 5 | D3D9 shader translator (SM3 bytecode to SPIR-V) | P0 for the menu picture | biggest single piece. RefShaderCache has the shaders |
| 6 | Ini parsing bug: InputAliases / ConfiguredAxisEmulationDefinitions garbled ("Missing closing parenthesis") | P1 | suspect a CRT string shim or lifter bug (wcsncpy/wcschr/wcsstr family). Breaks input mapping |
| 7 | Package loading speed (48 MB RefShaderCache, 64 MB OLGame.upk through lifted code) | P1 | check `[BUSY]` / `[ReadProgress]` lines; optimise hot loops (memcpy/zlib/LZO) |
| 8 | PhysX is fake (NxCreatePhysicsSDK, NxGetCookingLib, NxCreateExtension) | P1 | real physics needed to play, not for the menu |
| 9 | Audio (Wwise/AkAudio), game runs with -nosound | P2 | |
| 10 | Input: XInput shim exists; touch controls built, untested in game | P2 | LEAN R not visible in the first screenshot, label fit and button overlap to tidy |
| 11 | Unshimmed: FindResourceW, SteamAPI_Init, SteamGameServer_Init | P2 | Steam returning "failed" is fine offline |
| 12 | Lifted `lock` prefix is non-atomic | P2 | matters once real threads share data |
| 13 | SSE instructions not lifted (30k+ mulps/shufps/addps etc.) | P1 | needed for correct maths in rendering/physics |
| 14 | Performance for 60 fps on Snapdragon 7s Gen 3 | later | thread affinity, flag-liveness elimination, cheaper mem_translate, 720p + upscale |
| 15 | Hygiene: main repo should go private (artifacts hold lifted game code), debug.keystore committed | later | |

## 2026-12-12 (later): CRT "return 0" stubs found to be the likely cause of broken ini parsing / `Class None`
- Were silently returning 0: _wtoi, _wtoi64, _wtof, wcstod, wcstoul, _wcstoui64, strtol, strtoul, _strtoui64, strtod, strspn, strcspn, modf, frexp, ldexp, _isnan, _finite, qsort. Now implemented for real (qsort calls the guest comparator).
- STILL "return 0" (implement when they show up in logs): swscanf, swscanf_s, sscanf, sscanf_s, strtok_s, _itoa_s, fread/fwrite/fopen family (fclose, fgets, fseek, ftell, rewind, fflush), _fpclass, iswpunct, localeconv, wcscoll, _wcsicoll, _gmtime64_s, _wstat64, _ftime64, getenv, _beginthreadex/_endthreadex, __CxxFrameHandler3, __C_specific_handler, _setjmp/longjmp.
- Lesson: grep the log for `[DOES - SHIMMED]` of functions that are really stubs. A stub that returns 0 is much more dangerous than an unshimmed (MISSING) one because nothing says it failed.

## 2026-12-12 (13:30): found why the game stops: the game relies on C++ exceptions being caught
- ThrowStack decoded: `UPlatformInterface` analytics singleton getter (0x14029cce0) reads `AnalyticEventsInterfaceClassName` from config, gets "", StaticLoadClass throws "Failed to find object 'Class None.'". On Windows a try/catch up the stack catches it and the fallback class is tried. We have no real C++ exception handling (STUBS #2), so `_CxxThrowException` aborts.
- Workaround added: **lifter/overrides.json** lets us replace a whole game function with "return N". Used now: 0x14029cce0 returns 0 (= no analytics). Every override is a stub: list it here. Other throw sites will need the same trick or real EH.
- NxCreateExtension now returns the fake PhysX object (was 0 so the game called through a null pointer at 0x1407f3777).
- DeepSeek (Codebuff) commit f0088a6 reviewed: MISSED CALL lines now show rcx/rdx and repeat counts; PhysX vtable 512 slots; CreateDevice logs the device pointer. Good.
- D3D9 mapping from DeepSeek analysis: misses at 0x140bf7dc2/de2 = Device9::SetTexture (vtable +0x208, slot 65), 0x140bf7e0e SetRenderTarget (+0x128), 0x140bf7e28 SetDepthStencilSurface (+0x138), 0x140bfc474 CreateVertexBuffer (+0xd0). Target 0 means the game's device pointer is not our object (or our vtable slot is empty). Check `[D3D9.CreateDevice]` line + rcx on the next log.

## 2026-12-12 overrides (all return NULL until real C++ EH exists, #2)
PlatformInterface getters: 0x14029c590 CloudStorage, 0x14029c800 LocalStorage, 0x14029ca70 MicroTransaction, 0x14029cce0 Analytics, 0x14029cf50 Twitter, 0x14029d1c0 AppNotifications, 0x14029d430 InAppMessage.

## 2026-12-12 18:20 lifter: chained unwind chunks (major bug)
.pdata has 24,104 chunk entries (UNW_FLAG_CHAININFO) belonging to 7,868 parent functions (compiler splits cold code/epilogues).
We lifted every chunk as its own function, so jumps parent -> chunk became bogus calls (MISSED CALL target mid-function, e.g. 0x140f349e1)
and garbage state followed (Wwise crash in sub_140f34a80). Fix: read_chained_chunks() merges chunks into the parent's C++ function (labels/gotos).
Not tested locally (no capstone) - CI is the first run. If CI fails look at lifter/pe_lifter.py lift_function (chunks param).

## 2026-12-12 20:20 D3D9 caps / misc shims
- D3DCAPS9.DeclTypes (offset 236, NOT 240) was 0 -> engine said "Vertex element type N not supported" (table at 0x141ffd238 filled from caps) and crashed. Now 0x3FF, plus VS/PS20 caps, VertexProcessingCaps.
- Added trivial shims: SuspendThread, ResumeThread, SetFileAttributesW, FindResourceW, GetFileTime. (Threads are never really suspended - revisit with real render thread.)
- OPEN: game calls through a NULL D3D device/object (MISSED CALL rcx=0 at 0x140bf7dc2.., 0x140bfc5a8): need [D3D9.*] trace lines to see whether CreateDevice is ever called.

## 2026-12-12 21:00 log analysis
- Engine now reaches "Initializing Engine Completed" / "Finished loading level" / "Steamworks is disabled", creates D3D9 device twice (second after "Resizing to 1280x720").
- Crash now: sub_140bfc640 (vertex declaration creation) because every IDirect3DDevice9::Create* returns S_OK without writing the out-pointer -> engine holds NULL objects. FIX IN PROGRESS: real COM resource objects (D3D9 resource objects task for DeepSeek).
- GFx/Scaleform flood: "Error: Too few parameters for Object.registerClass (0)" - ActionScript native call sees 0 args. Probably a lifter/ABI issue in GFx native fn arg count. TODO investigate.
- Device pointer field at [obj+0xc] (packed struct, ppDevice=...834) is read back as 0 at 0x140bfe668 (GetBackBuffer-like call). Check after objects exist.

## 2026-12-12 23:10 first run without crash
- Game now runs minutes: D3D9 device, textures, vertex buffers/decls created, Clear(0x00000000) x5 -> screen black. Then spun at 100% CPU.
- Spin causes: (1) DirectInput8Create returned 0 with no object -> NULL IDirectInputDevice8 polled in a loop at 0x140c45178 (GetDeviceData, rdx=0x18=sizeof(DIDEVICEOBJECTDATA)). Now a fake DInput8 (all DI_OK, no events, zeroed state). TODO: feed touch/gamepad look+buttons into GetDeviceState/GetDeviceData. (2) GetMessageW returned instantly (12M calls/s). Now sleeps 4 ms, returns WM_NULL.
- Still unshimmed: SteamAPI_* (game says "Steamworks is disabled" - ok), UI script flood "Too few parameters for Object.registerClass".
- Still no SetStreamSource/DrawPrimitive/shaders translation (all S_OK stubs).

## 2026-12-12 23:40 font throw + diagnostics
- Spin fixed. Next C++ throw: "Failed to find object 'Font None.Times New Roman'" from font-by-name helper 0x140b8b4e0 (StaticLoadObject flags 0 still throws in this build; Windows catches). Overridden to return NULL (rax=0). Third instance of the same pattern (7 PlatformInterface getters, now Font) => REAL C++ EH is now the P0 (design idea: lifter emits per-call state from IPtoStateMap in FuncInfo, host try/catch in lifted fn, call catch funclets with establisher frame; funclets are chained pdata chunks).
- Lifter now prints/writes "unlifted_report.txt" (count of unlifted mnemonics) -> read in CI log. Suspect: UI script flood "Too few parameters for Object.registerClass (0)" = float/SSE conversion or unlifted instr in GFx AS VM.

## 2026-12-13 EH phase 1 done (shims/eh_unwind.{h,cpp}, tools/eh_test)
Library: find_runtime_function, virtual_unwind (x64 unwind codes v1/v2, chained), find_cxx_catch (FuncInfo/IPtoState/TryBlock/HandlerType matching, destructor unwind actions). Tested vs OLGame.exe: 3 pass. NOT hooked into _CxxThrowException yet.
Note: font helper 0x140b8b4e0 has 0 try blocks (only unwind actions) => its catch is higher up the stack.
PHASE 2 TODO (lifter): emit catch funclets as callable fns; per-function resume labels; host try/catch in lifted fns; call unwind_actions funclets (rdx=establisher) and the catch funclet (returns resume address in rax); restore regs_at_frame/rsp.

## EH phase 1b: run_unwind_actions (merged, not hooked in yet)
- Caveat for phase 2: funclets are called via dispatch, so before each call push a return address (rsp-=8, write sentinel) and set rdx=establisher; do not reuse regs_at_frame.rsp directly or the funclet's `ret` pops the wrong slot. Place the call frame below the deepest live frame.

## Lifter: packed SSE was unlifted (fixed)
- CI unlifted report showed ~38k skipped instructions (mulps/shufps/addps/cvtps2pd/rsqrtss/...). They executed as no-ops => broken vector/matrix math. Now lifted by lift_packed_sse (+leave, lahf/sahf, cld/std/clc/stc/cmc, prefetch, ldmxcsr/stmxcsr). Still unlifted (rare): x87 (fadd/fld/fist...), string scas/lods/stos variants without rep, cmpsb/cmpsd string, cpuid, rcl, in/out, retf, a few 'mov' forms. Recheck unlifted report after next CI.

## Main thread wait on event 0x7685
Static read of `binaries/OLGame.exe` (`llvm-objdump -d --x86-asm-syntax=intel`, import names from the PE import table):

- **0x140c541c0 (contains the stall loop 0x140c542f8..0x140c5431f)** is a buffer-consumer pump. `[this+0x10]` is an index into a two-slot array (`[this]`, `[this+8]`). One call to `vtable+0x18` first, then per pass: flip `idx = (idx+1) & 1`, `QueryPerformanceCounter`, then `while (slot->vtable+0x28(100ms) == 0) { 0x140287380(); }`. `0x141ed27a0` counts passes; `0x141ffd0d0` accumulates the wait time. It returns only when the slot's event is signaled, that is when the producer finished that buffer.
- **Event 0x7685** is therefore the "buffer done" event of one of those two slot objects, not a global UE3 event. The set path in the same class (0x140c53b7a, 0x140c53be6) takes the critical section at `[obj+0x18]` and calls `vtable+0x20` (set/trigger) on the event object at `[obj+8]`.
- **0x140287380** is a lazy Scaleform/GFx system tick: it clears a few globals on first use, calls `[0x141dfb018]->vtable+0x38` (GFx system advance) and tail-jumps to 0x1400fa6f0 or 0x1400fb3a0. So the main thread does UI work while it waits: it is a UI/render sync wait, not a logic deadlock.
- **0x140c43940 (entry of tid 1018)** is a Windows message-pump thread: `GetMessageW(&msg,0,0,0)` in a loop, and on `WM_USER 0x400` it installs (`SetWindowsHookExW(13, 0x140c42400, GetModuleHandleW(NULL), GetCurrentThreadId())`) or removes that hook. 0x140c42400 handles `WM_KEYDOWN`/`WM_KEYUP` for `VK_LWIN`/`VK_RWIN`, so it is an input/overlay thread. Our `GetMessageW` shim always returns 1 with `WM_NULL` and never delivers `0x400`, so this thread spins (4 ms per call) and the hook never runs.
- **0x1400fadb0 (entry of tid 1020 and 1022)** is a 5-byte `jmp 0x1400f9c60`, a thread finish/wrapper routine: it calls virtuals on the objects at `[rcx]` and `[rcx+0x10]`, clears `[rcx+0x10]` when `[rcx+0x24]==1`, calls `CloseHandle([rcx+8])` when `[rcx+0x20]==1`, unregisters the thread object through the global at `0x141ff92c0`, then returns 1. It is Scaleform-area code next to `GFx::System`.
- **Likely signaller**: not tid 1018, which only pumps Win32 messages. The event belongs to a buffer that the Scaleform/GFx side fills, so the producer is most likely one of the two threads that start at 0x1400fadb0 (1020, 1022) or a thread they wake. If those two never reach the set path (0x140c53b7a), the main thread waits forever with 100 ms timeouts and only pumps GFx.
- To confirm at runtime: `[THREADAPI]` shows the last shim API of every thread, `[SETEVENT]` shows the first 3 signals per handle (so 0x7685 can be watched), and uncapped `[CreateEvent]` lines name the thread that made handles >= 0x7600.

## Override 0x140b60090 (crash stub)
SIGSEGV at sub_140b60090+0x7d0 (fault 0x3474044b0). Function uses AK::IAkStreamMgr (m_pStreamMgr @0x142022a80, NULL: Wwise not initialised) and a descriptor table at 0x141e4b100 whose entry 0 is NULL. Skipped (rax=0). Revisit with audio / Scaleform renderer.

## Audit1 batch (DeepSeek AUDIT.md, verified by hand)
- Done: jump-table scan no longer stops at out-of-function entries; LOCK-prefix serialised via global spinlock; guest paths collapse `..`; XInput registered (ordinals 2-5) so touch/gamepad state reaches the game; PulseEvent waits 2 ms before reset.
- Audit items C1-C4 (D3D9 arg slots) are WRONG: it forgot `this` in rcx, existing code is right.
- Still open: message queue (GetMessageW), unknown handle -> WAIT_FAILED, COM refcounts atomic, Steam shim registration, EH phase 2, D3D9 draw calls.

## 2026-12-19: status check
- Real now: sync objects, SSE, EH phase 2 (flag), D3D9 on Vulkan + SM3 shader translator, XInput/touch, cubemaps, lock prefix (global spinlock, correct but serialised).
- Still stubs: PhysX (fake), audio/Wwise/Bink, Steam, network, and the ~55 MSVCR100 "return 0" names in `kStubZeroSyms` (sscanf/swscanf, fread/fwrite/fclose/fgets, _setjmp/longjmp, getenv, _wstat64, _beginthreadex ...).
- Those CRT stubs now log `[STUB HIT] name xN` (calls 1,2,4,8,...). Implement the ones that show up in a real run first.
