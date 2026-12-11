# Outlast Android recomp: handoff for a new session

Owner: Ayush (India, phone talks via Termux). Target device: **Snapdragon 7s Gen 3, Adreno 810** (Android).
Repo: Ayushraj11221/outlast-android-recomp (public; game binaries live in a separate PRIVATE repo, never commit them here).
Rules: no package installs in the Claude workspace; builds run in GitHub Actions (Phase 5 builds the APK, push to main triggers it). Keep replies short and plain: the user reads on a phone. Never commit game files.

## What it is
OLGame.exe (x86-64, Unreal Engine 3) is lifted to C++ by `lifter/pe_lifter.py`, compiled for ARM64, with Win32/MSVCR100/D3D9 etc. as shims in `shims/`. Guest memory is mapped through `outlast::mem_translate`; calls into non-lifted code go through `dispatch_indirect_call`.

## Where we are (2026-12-12)
Boots through CRT init, UE3 name table, all .ini configs, then Direct3D9 device creation. Stops at:
`Failed to load PhysX Loader dll!` -> MessageBox -> exit. Last build with the AI Studio commit adding GetProcAddress/PhysXLoader64 handle/CreateThread: check Actions for result (a duplicate GetFileSize was removed in 0541184).
Log: `/sdcard/Outlast/iat_trace.log` (huge; ask the user to attach the file, not paste).

## Fixed so far (lifter and runtime bugs worth remembering)
- Functions were cut short (exported size ignores gaps). Now use .pdata end + next function.
- Unlisted functions reachable only by call/jmp/lea or vtable pointer were never lifted (`pointed_to_code`).
- Added lifting: repe/repne scas/cmps, lock prefix, 1-operand mul/imul, in-function switch jump tables.
- Assert hook `outlast_trace_assert_state` must be non-extern-C, const ctx. Prints [ASSERT] + [STACK].
- `[MISSED CALL] target=0x..` lines show indirect calls that hit nothing (remaining ones target 0x0).
- D3D9 COM methods now go through `com_method<>` (registers in dispatch table, pops return address). Caps report SM3.0.

## Working method
Stub what blocks, log it, reach the menu, replace stubs by priority. Every stub is tracked in **STUBS.md** (read it before adding shims). Update it in the same commit as any new stub.

## Next steps, in order
1. **PhysX**: game needs PhysXLoader64 + PhysXCore etc. Options: (a) lift the PhysX DLLs with the same lifter, (b) write a stub PhysX that satisfies the game's NxCreatePhysicsSDK calls with simple collision. Decide after reading what OLGame calls from the loader.
2. **Threads**: CreateThread exists from the AI Studio commit; verify real threads vs. run-inline, plus TLS, events, critical sections under real concurrency. `lock` prefix is currently lifted as NON-atomic: make Interlocked*/lock ops use std::atomic before enabling multithreading.
3. **Graphics**: replace the placeholder D3D9 stub with real D3D9->Vulkan via DXVK. Try Mesa Turnip with libadrenotools first; stock Qualcomm driver as fallback (check whether Adreno 810 is supported by the Turnip build before relying on it).
4. **Fast iteration**: add `--function` / `--module` re-lift options to the lifter so single fixes do not need a 15 min full build; cache shards by hash.
5. **Bulk error pass**: emit one report per run (unlifted mnemonics, missed calls, unshimmed imports) and fix in batches. The build already prints unlifted instruction counts; big remaining groups were SSE (mulps/shufps/addps, 30k+) which matter once rendering/physics run.

## Performance plan for 7s Gen 3 (Adreno 810)
Hardware (verify on device with `/proc/cpuinfo`, `getprop`): 1x Cortex-A720 prime + 3x A720 + 4x A520 efficiency cores. The A520 cores are slow; heavy game code on them will stutter.
- **CPU mapping**: pin UE3 game thread and render thread to the A720 cores (not both on the same core); audio, streaming/IO and decompression threads to A520. Use `sched_setaffinity` per thread with core list read at startup; never trust fixed core numbers. Avoid the OS moving the game thread to little cores (set a high priority, consider Android performance hints / ADPF `PerformanceHintManager`).
- **Recompiled code speed**: compile with -O2/-O3 for armv9-ish baseline allowed by A720 (armv9.0 but keep armv8.2+dotprod unless verified), LTO, and PGO from a real run later. Replace the CPUContext struct memory traffic: keep hot values in locals within a function, stop writing flags unless read (flag liveness analysis in the lifter), inline small lifted functions. This is the biggest CPU win and why other ports reach only ~25-40 fps.
- **Memory translation**: `mem_translate` runs on every access. Make guest image/stack mappings fixed-offset so translation is one add, drop branches for the hot ranges.
- **Graphics**: target 720p or lower render scale with upscaling; DXVK async pipeline compile, persistent pipeline cache, shader pre-warm. Adreno 810 is a mid-range GPU: expect to need lowered shadows/effects (the ini `SystemSettingsMobile` profile exists in the game config as a start).
- **Thermals**: 7s Gen 3 throttles. Provide a 30 fps cap option and frame pacing (AChoreographer / Swappy).
- **GOAL: 60 fps minimum** (user's decision; Winlator already runs Outlast at 60 on this phone via DXVK+Turnip, so the GPU path is proven; the recompiled CPU code is the thing to make fast). Benchmark against Winlator: same scene, same settings, record fps and frame times for both.
- Older note (before the 60 fps goal): Honest expectation: another Outlast port reports 25-40 fps at 720p on a Pixel 6 (Mali-G78); the 810 is likely not faster, so plan for 30 fps with a cap, then optimize.

## References (study structure only, do not copy code, licences unchecked)
VinTeRuS/outlast-re (Outlast, DXVK, SDL2), phys-winner/pc_decomp_ut3 (UE3, GLES + DXVK + Turnip), Plastiquewind/BatmanArkhamCityRecomp (Turnip via libadrenotools, per-function re-lift, crash journal).

## Hygiene
- The repo is public and its Actions artifacts contain lifted game code. Strongly advised: make it private (user was warned; their decision).
- `debug.keystore` is committed; fine for debug APKs only.
