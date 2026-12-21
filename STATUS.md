# CURRENT STATE (updated 2026-12-21) - READ THIS FIRST

Project: static recompilation of Outlast (UE3, x86-64 PE) to C++ for Android ARM64 (Snapdragon 7s Gen 3, Adreno 810). Goal: 60 fps.
Pipeline: lifter/pe_lifter.py lifts OLGame.exe (~128k functions) to C++ shards, runtime/cpu_context.h is the CPU/memory model, shims/ reimplement Win32, CRT and D3D9 (recorded in d3d9_recorder.cpp, rendered with Vulkan in d3d9_vk_renderer.cpp, SM3->SPIR-V in sm3_spirv.cpp). A lifter/ or cpu_context.h change forces a ~40 min CI rebuild, shim-only changes about 5 min.
CI builds up to 3 APKs in parallel (separate workflows): SAFE (phase5-apk-build.yml, APK Outlast-Android-Recomp-v0.1.apk, conservative), FAST-C (phase5-fastb-apk-build.yml, FASTC.apk) and FAST-D (phase5-fast-apk-build.yml, FASTD.apk). Lifter switches are env vars exported in each workflow's "Run full binary lift" step: OUTLAST_FAST_STACK, OUTLAST_FAST_RODATA, OUTLAST_FAST_TSO, OUTLAST_FAST_FLAGS (all default OFF in the lifter), plus -DOUTLAST_CALL_CACHE=0/1 (runtime/cpu_context.h, default 1).

## Done
Black screen fixed (fill mode, viewport reset, cubemaps), fake fps counter removed, per-Win32-call bookkeeping gated behind /sdcard/Outlast/diag.txt, shards built -O2, D3D9 draw path caches (gemini-perf5), profiler with per-thread busy/wait split. TSO (acquire/release) emulation stays ON by default for correctness.
Lifter fixes found in the last days: (1) false LOCK detection: the lifter looked for byte 0xF0 anywhere in the first 4 instruction bytes, so ordinary instructions (cmp esi,eax = 3b f0 ...) were wrapped in the global x86 spinlock; now uses capstone insn.prefix (_has_lock_prefix). (2) emulated TLS (__emutls_get_address) was inlined into every mem_translate; now out of line (mem_translate_teb_slow). (3) FLAG DROPPING BUG (cause of the deterministic boot crash ~20 s in, logs w49, w54, w56): xadd is emitted as ONE line containing the memory write and update_flags_add, and _apply_flag_mode deleted the whole line when the flags were dead, removing 75 of 175 lock xadd (refcounts/counters) -> memory corruption. Fixed in commit 14cc344: only standalone update_flags statements may be deleted. Not yet verified on device.
FAST_TSO (per-function sync profile, mirrors project-biohazard-aot compute_sync_profile): outside functions that contain lock/xchg/cmpxchg/xadd/pause/fence instructions, accesses use relaxed atomics (mem_read_relaxed / mem_write_relaxed). The first version used plain memcpy loads, the compiler hoisted polling loads and the game hung at boot (w57: no frames, render thread spinning at 99 percent). Relaxed version not yet verified on device.

## Test status (device logs are /sdcard/Download/wNN.txt)
SAFE build boots and runs (w53) but crashed intermittently once (SIGSEGV fault 0xfffffffffff800, unsymbolised, cause unknown, maybe a race the old fake global lock used to hide). FAST-A (no flags, plain TSO) hung at boot (w57). FAST-B (flags on) crashed at boot (w56). Next: test FASTD and FASTC (w58, w59).

## Performance
Heavy scenes: about 3500 draws/frame, about 136 ms/frame (7 fps). Light scenes about 700 draws, 14-17 fps. The render thread (t1021) is 98 percent busy and the main thread (t1001) waits on it; GPU wait is about 2 ms, so it is not the GPU. About 35 ms/frame is our shim and Vulkan draw code (about 10 us/draw), about 100 ms is flat lifted game code. Generated code is about 12 ARM64 instructions per x86 instruction (target 3-5). Measured by Gemini on sub_1408ea7d0, sub_14080af40, sub_14080c0e0: baseline 26.7k ARM insns, stack+rodata 22.8k, +FAST_TSO about 15.9k. OUTLAST_LOCAL_REGS=1 (registers in locals) was much worse (22x), OUTLAST_FUSE_CMP=1 (fused cmp+jcc) saved 9 percent of flag stores but made code 1.8 percent bigger, both left off.
Reference project with the same problem solved: github.com/Ayushraj11221/project-biohazard-aot (private, MIT): Cranelift JIT and AOT for an x86-64 PC game on Android. Useful ideas: jit/src/lower.rs (compute_live_flags, compute_sync_profile, tso_for_mem, flush_state_for_call_or_ret) and port/RECOMP_STATUS.md.
Graphics bug still open: the picture is streaky and smeared; first bad render target not found (a diag run is needed: touch /sdcard/Outlast/diag.txt, play 1 minute, collect d#/scenegeo/composite lines and frame*.bmp, then rm the file).

## Rules and tools
Never touch or commit game files, keys or the /sdcard/Outlast folder (read only). Agents push only to named branches, never main; Claude reviews and merges. Logs are text only. Gemini Antigravity quota can run out; a new account must run: cd ~/outlast-recomp && git stash --include-untracked ; git fetch origin && git checkout -B <branch> origin/main. Other notes: STUBS.md (stubbed Win32/CRT functions), HANDOFF.md, CLEANUP.md.

---

# Outlast Android Static Recompilation — Project Status

---

## CURRENT STATUS (2026-12-18) — read this first

**Works:** boots, loads, reaches the main-menu level; renderer turns ~3,500 draws/frame into Vulkan (Adreno); all 108 shaders translate/validate; scene HDR target contains a real image (asylum room, max ~0.6).
**Broken:** screen is black. Presented backbuffer max ~0.0005. Speed ~2-5 fps (CPU-bound immediate renderer, ~3,600 draws/frame, lifted code + TSO emulation, unoptimised build).

**Findings so far**
- Shader maths is correct: `tools/shader_diff` (SM3->SPIR-V on SwiftShader vs a Python reference) matches on 70/72 ps (2 are exp/log precision only).
- Cubemap `UnlockRect` bug fixed (cubes were never uploaded); surface `UnlockRect` fixed too.
- Final composite (ps 9a0bfab9) multiplies by a colour-grading LUT (256x16, generated by ps c3d811e1 from a game texture with c8.x=0, c9.x=1). The generated LUT is ~90% black => composite output ~0. Test build 693cf66 forces identity LUT (c8.x=1, c9.x=0); disable with `/sdcard/Outlast/nolutfix.txt`. **If the screen becomes visible, root-cause why the game's LUT texture arrives black** (texture upload / lock pitch / streaming) and remove the hack.
- The HUD fps used to count an idle shell loop (fake 50k fps); it now shows real presents (e35c584). Idle loop sleeps 8 ms.
- Game content (OLGame/Engine, several GB) lives only on the phone in /sdcard/Outlast; the private repo has only OLGame.exe + DLLs, so the game cannot be run in the cloud.

**Debug tooling:** logs in /sdcard/Outlast (iat_trace.log, app_events.log, exit_reason.txt, crash_last.txt, frame*.bmp, shaders/). `[VKR]` lines: stats every 60 presents, dumps at frames 100/150/200/300/500 (`dump`, `grid`, `art` text maps), per-draw trace at frame 100. `/sdcard/Outlast/maxdraw.txt` limits draws per frame. See CLEANUP.md for what to remove once the game works.

**Next:** (1) get a visible picture; (2) fix LUT root cause; (3) performance (batching, remove logging, strip/LTO, -Os cold code); (4) audio, input, Steam shim, `[MISSED CALL] target=0x0`.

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
