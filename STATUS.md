# CURRENT STATE (2026-12-25 17:05 IST, Claude) - READ THIS FIRST

## After first device run of the render fixes (2026-12-25 22:00)

Still broken: static world surfaces show warped streak/triangle patterns; no menu/HUD.
Jeep and player dynamic shadow look right, so suspect baked lighting.
Fix pushed (untested): ps input dcl now respects the write mask (packed semantics were
overwriting each other). Verify with the log line "uses packed input registers"; if it
never appears, this was not the cause. For the menu, read skip{...} counts in the log
while the menu is on screen.

## RENDER FIXES (2026-12-25 night, Claude) - built in CI, NOT yet tested on device

Implemented (Gemini's unpushed list, redone from scratch):
- Default render target 0 is now the back buffer (was a separate, never-shown surface).
- GetRenderTarget(1..3) with nothing bound returns D3DERR_NOTFOUND.
- Resources store the full 64-bit device pointer (GetDevice returned a truncated one).
- Sampling a bound colour/depth target now samples a copy (feedback loop).
- sRGB write, depth bias, two-sided stencil (caps 0x1FF), separate alpha blend.
- Instancing (SetStreamSourceFreq), vertex shader textures.
- Render-target uploads are recorded in draw order; state cache reset after readback.
- Diagnostic: `/sdcard/Outlast/whitetex.txt` makes surface textures white. If the
  triangle patterns stay, they are geometry/lighting; if they go, texture decoding.
  Delete the file afterwards.

Host tests: res 209, state 109, rec 173, all pass. No device run yet. Check:
menu/HUD visible, surfaces, night vision, fps, crashes.

## Goal and setup
Static recompilation of Outlast (UE3 + Scaleform, D3D9 SM3, x86-64) to Android ARM64. Device: Snapdragon 7s Gen 3 / Adreno 810, goal 60 fps. The user works from a phone only: batch fixes into as few test rounds as possible, keep messages short.
- `main` = universal build. `perf/sd7s-gen3` = device-specific tuning only (armv8.4-a, tune cortex-a720); do not merge it.
- CI: `.github/workflows/phase5-apk-build.yml`. Shim-only change ~5 min; lifter/ or cpu_context.h change ~40 min. Compiled shards are reused only within the same branch.
- Log on device: `/sdcard/Outlast/iat_trace.log` (PERF lines appear in logcat). Switches in `/sdcard/Outlast/`: `diag.txt`, `noshadow.txt`, `maxdraw.txt`, `probe.txt`.
- Game files live only on the phone and in the private bins repo. Never commit them.

## What works (verified on device by the user)
- Boot, 3D rendering upright and full 16:9 (rotation fix 2a9ff04, DXT1/format/clear fixes 19cff18).
- Menu background scene. Pressing A starts the game; in-game camera and controls work (menu is running but invisible).
- In-game 8-46 fps depending on the scene (menu scene ~7-8 before).

## What is broken
1. No 2D UI at all: main menu, logo, HUD, notes screen (the notes scene shows only its blurred background).
2. Surfaces show angular triangle-shaped patterns (doors, arch, car, interiors), purple noise on door glass, black blotches in night vision. Pavement looked right at the start and bad after night vision / later. Silhouettes of arches and wheels look right, so it may be UVs/tangents/lighting more than positions. Not diagnosed.
3. Performance: CPU bound, mostly lifted code on the render thread.

## Changes on main today and their real effect
- printf family returns -1 on truncation (was cutting every long FString, which broke generated .ini files). Game reached gameplay in builds around this change; which change mattered is not proven. Width/precision and sprintf arguments fixed too.
- Render size read from ResX/ResY in the game's ini files (fallback 1280x720).
- Unique content version per resource (address reuse could match stale GPU copies). The user reports the build with it changed NOTHING visible, so it is NOT the cause of the corruption. Real bug by code reading, fix kept.
- printf trace lines only for errors/warnings unless diag.txt. No reported speed change.
- `noshadow.txt` switch added; no result reported yet.

## Findings (code reading unless said otherwise)
Missing in `shims/d3d9_vk_renderer.cpp`:
- Depth bias / slope-scale bias: not applied at all (UE3 uses it for shadows).
- Two-sided stencil (CCW stencil states): not applied (used by light/shadow volumes).
- Separate alpha blend and sRGB write: not applied (sRGB sampling IS implemented).
- SetStreamSourceFreq (instancing) is recorded in d3d9_state.cpp but the renderer always draws 1 instance.
- Vertex shader texture fetches get black dummy textures.
UI:
- rt0 gets only the composite draw in menu frame dumps: no Scaleform draws reach the backbuffer.
- Scaleform loads all its views (MainMenuView, PauseMenuView, LoadGameView...). Only font warning: "Times New Roman" in the credits.
- [MISSED CALL] target=0 sites (0x140b2ae90, 0x140b81b85, 0x140bf7dc2, 0x140ae4c29...) are not per-frame and none was tied to UI drawing. 0x140bf7d70 is D3D9Drv code; 0x140802209/0x1407f37e6 are PhysX init.

# Earlier state (2026-12-25 morning, Gemini)

**Branch:** `fix/d3d9-renderer-bugs` (based on `main` `b93bed6`). **CI builds succeeded** for both commits (`51640318371` for `19cff18`, `51707601947` for `2a9ff04`; shim-only fast rebuild ~3.5–5.5 min).

## What was fixed on `fix/d3d9-renderer-bugs` (verified on device)
1. **Commit `19cff18` — D3D9/SM3 correctness fixes (no extra logging added):**
   - **DXT1 (`BC1`) wrong offset / 8-byte OOB read** (`shims/d3d9_vk_renderer.cpp`, `decode_bc_block`): reads endpoints/indices from `dxt1 ? s : (s + 8)` instead of always `s + 8`.
   - **`cpu_gen` ping-pong, read-only unlocks, depth uploads**:
     - `shims/d3d9_resources.cpp`: tracks `locked_readonly` (`D3DLOCK_READONLY = 0x10`) in `lock_rect_common` / `unlock_common` and skips `dirty_bump` on read-only unlocks.
     - `shims/d3d9_resources.cpp`: `dirty_bump` bumps `container->cpu_gen` only when a container exists (single source of truth).
     - `shims/d3d9_vk_renderer.cpp`: `get_target` compares against `owner.cpu_generation` (was `v.cpu_generation + owner.cpu_generation`) and skips `upload_texture` when `depth == true`.
   - **Skipped clears on `SHADER_READ_ONLY_OPTIMAL` targets** (`shims/d3d9_vk_renderer.cpp`, `on_draw`): checks `pc_color || pc_depth || pc_stencil` in addition to layout before sampling, calling `flush_clear`.
   - **Format swizzles** (`shims/d3d9_vk_renderer.cpp`, `map_format`): `D3DFMT_A4R4G4B4` (`26`) fixed to `{G, R, A, B}`; `X8B8G8R8` (`33`) sets `m.swz.a = ONE`; removed unused `I` alias.
   - **SM3 interpolant location collisions** (`shims/sm3_spirv.cpp`, `io_location`): `TEXCOORD0..9 -> 0..9`, `COLOR0..1 -> 10..11`, `FOG/NORMAL/TANGENT/BINORMAL -> 12..15`, higher indices (`TEXCOORD10..15`, `COLOR2..3`, `PSIZE`, default) `-> 16..28`.
   - **Secondary**: `get_texture` stale check now checks `im.d` and (for non-RT) clamped `im.levels`; `D_POW` in `sm3_spirv.cpp` clamps `abs(a)` with `1e-6f` before `G_Pow`.
   - Note: `g++ -std=c++17 -fsyntax-only -Wall -Wextra` passed cleanly on `sm3_spirv.cpp` and `d3d9_resources.cpp`; `d3d9_vk_renderer.cpp` requires Android NDK `vulkan/vulkan.h` (verified via CI).
2. **Commit `2a9ff04` — Rotated/squashed display fix (`shims/dxvk_adreno_backend.cpp`):**
   - Root cause: `sci.preTransform = caps.currentTransform` on a landscape Android view where the panel is naturally portrait (`ROTATE_90`/`270`), while `do_present()` does an axis-aligned `vkCmdBlitImage`. Result was a 90°-rotated, horizontally squashed strip.
   - Fix: prefer `VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR` when in `caps.supportedTransforms`, swap `swapchain_extent_` from portrait to landscape when overriding a 90°/270° `currentTransform` to `IDENTITY`, and print `curTransform`/`preTransform` in the existing `Vulkan swapchain created` log line.

## Verified on device (2026-12-25)
- **Visuals are now clean, upright, full 16:9!** Confirmed on phone screenshots at frame 36 (upright wheelchair hallway) and frame 554 (the real menu's slow ~25° Dutch-angle tilt looking at the glowing window/doorway, matching the real PC game reference).
- **No crashes** through frame 554+; `texUp` stopped climbing (`201–206`, no RT ping-pong); `skip{decl=0 shader=0 pipe=0 ring=0 vb=0 rt=0 topo=0}`; `texDummy=0`; `[VKR] vertex formats NOT supported for fetch: none`.
- **LUT is alive:** `lutsrc` has real non-black gradient pixels (`ff000000 ff030d07 ff0d2017...`), `rt8` `256x16` `maxRGB=230 litPixels=3816/4096`.
- **Performance (unchanged, still CPU-bound ~7–8 FPS):** `wall ~6375–7915 ms / 60 frames` (~106–132 ms/frame), `draws ~209k–213k / 60 frames` (~3,500 draws/frame), `renderer: draw ~1.7–2.1s, clear ~110–140ms, present ~70–96ms` (~33 ms/frame, `draw_us ~8.2–10.0`), `gpuwait=2–5ms` (GPU idle). `t1021` (render thread) is 99.8% busy running lifted UE3 code; `t1001` (main thread) is ~83% blocked in `WaitForSingleObject`.
  - Breakdown from `diag` at frame 100: `rt3` (`768x768` shadow map, `d3dfmt=114`) = **2,682 draws**; `rt1` (HDR scene, `d3dfmt=113`) = **827 draws**; `rt4` (light/shadow attenuation) = **24 draws**; everything else = 1–7 draws.

## Open issues / exact next steps (do NOT re-diagnose from scratch)
1. **Main menu UI (`OUTLAST` logo + `Continue/New Game/...`) is missing:**
   - **Confirmed from `outlast_menu` (frames 100, 150, 200, 300, 500):**
     - `rt0` (`1920x1080`, `fmt=44`, `d3dfmt=21`) has **`draws=1` on every single dumped frame** (only the `ps=9a0bfab9` composite draw). Zero Scaleform GFx UI draws reach `rt0`.
     - Scaleform **is** loaded and running: logs show `OLFrontEnd.Manager`, `MenuManager.as`, `MainMenuView.as`, `PauseMenuView.as`, `TabMenuView.as`, and `CreditsContainer`.
     - Minor warnings: `No user event handler interface is installed; Mouse.hide failed.` and `Missing font "Times New Roman" in "_level0.manager.CreditsContainer.Credits.instance203.instance202"` (`Imports: "..\MenuAssets\MenuAssets.swf"`).
   - **NEW BUG #1 — `.ini` line truncation (~128 chars) inside engine/shim (NOT on disk!):**
     - `outlast_menu` shows UE3 `ImportText` errors for `ManualAutoCompleteList`, `PlatformInputKeys`, and `InputAliases` where lines are truncated ~128 chars and concatenated onto the next line (e.g. `ButtonFontMarkupString="STAInputAliases=(...`).
     - `outlast_menu2` proved `BaseInput.ini` **is completely intact on disk**, and `ReadFile` copies raw bytes cleanly (`asked=26739 got=26739`). So **a shim or lifted string/config parser** (check `msvcr100_shim.cpp`, `kernel32_shim.cpp`, or `fgetws`/CRT copy functions) is truncating strings around ~128 bytes or eating newlines. This breaks controller/menu `InputAliases` too.
   - **NEW BUG #2 — Hot `[MISSED CALL]` sites in `outlast_menu2`:**
     - `from=0x140ae4c29` (`target=0x0`, `rcx=0x20`, `rdx=0x0`) and `from=0x140ae4c35` (`target=0x770fe00000`, `rcx=0x20`, `rdx=0x0`) — **hit 512+ times**!
     - `from=0x140b81b85` (`target=0x0`, `rcx=0x0`) and `from=0x140b81bb7` (`target=0x0`, `rcx=0x0`) — **hit 128+ times**!
     - `from=0x140b2ae90`, `0x140b2aed4`, `0x140b2aeef` (`target=0x0`, hit 8×) and `from=0x1411c0d7f` (`target=0x0`, hit 1×).
     - `target=0x770fe00000` is suspiciously page-aligned; disassemble those exact `OLGame.exe` addresses first (likely explains missing Scaleform/D3D/font/input callback).
   - **No D3D9 warnings:** `outlast_menu2` had zero `D3DRES.`, `StretchRect`, `NO-OP`, or `INVALIDCALL` messages.
   - **Next step for next agent:** (a) Disassemble `0x140ae4c29`/`0x140ae4c35`, `0x140b81b85`/`0x140b81bb7`, and `0x140b2ae90` in `OLGame.exe` (via `outlast-bins-private`); (b) Find why `.ini` lines get truncated ~128 chars when `BaseInput.ini` is intact on disk (check CRT/string shims); (c) Only after Scaleform actually issues draws to `rt0`, fix missing `SEPARATEALPHABLEND` / `srgb_write_enable` / two-sided stencil / UP bindings in `d3d9_vk_renderer.cpp`.
2. **Intros & audio intentionally disabled during bring-up:**
   - `shims/kernel32_shim.cpp:1200-1205` passes `-nosound -nomovies` to `OLGame.exe`.
   - `shims/media_audio_shim.cpp:16-26` stubs all 19 `BINKW64.DLL` functions to return `0`.
   - Leave `-nosound -nomovies` off until menu + rendering are complete; then wire audio first.
3. **FPS (CPU-bound ~7–8 FPS; Winlator runs at 60 FPS on same phone):**
   - 71% of frame time (~87 ms) is lifted UE3 code on `t1021`; 29% (~33 ms) is D3D9 shim/Vulkan draw submission.
   - Highest-leverage immediate test: `DynamicShadows=False` in `/sdcard/Outlast/Engine/Config/BaseSystemSettings.ini` (cuts the 2,682 shadow draws/frame; do NOT give the user slow `find` commands in Termux, use the direct path).
   - Longer-term: native HLE replacements for hot functions, reducing per-draw overhead in `d3d9_recorder`/`d3d9_vk_renderer`, VMA (`vk_mem_alloc.h`), `volk`, hardware BC support (`textureCompressionBC`) with `bcdec` fallback, or migrating to `dxvk-native` (`dxvk_adreno_backend.cpp` already exists).
4. **Remaining secondary renderer bugs (not blocking current image, worth fixing after menu):**
   - `decl_format` uses `USCALED`/`SSCALED` while `get_device_caps` advertises `DeclTypes = 0x3FF`.
   - `on_draw` binds black dummy textures for VS samplers.
   - `get_pipeline` ignores `SEPARATEALPHABLEND`, `srgb_write_enable`, two-sided stencil, depth bias, and hardcodes `has_fill_non_solid()` to `true`.
   - `buffers[va]`/`images[va]` keyed only by raw pointer (ABA risk on recycled addresses); UP draws with >1 stream leave stale buffers on streams > 0.
   - Earlier `w62` snippet had a `SIGSEGV` (`reason=2 status=11`, no backtrace); `19cff18` fixed the DXT1 OOB read, and the new build has not crashed. Keep an unstripped `.so` artifact when stripping for release.
5. **Merge note:** `fix/d3d9-renderer-bugs` is NOT merged into `main` yet (agents push only to named branches).

---

# Previous state (2026-12-21)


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
