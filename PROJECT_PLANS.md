# Outlast Android Static Recomp — PROJECT_PLANS.md

> **MANDATORY AGENT PROTOCOL (`agy`):**
> 1. **Read First:** Read this file at the start of every task. **NEVER** read, dump, or inspect `binaries/*` or `build/olgame_symbols.json` in full locally (query `build/olgame_symbols.json` via short Python one-liners only).
> 2. **Self-Prune After Every Commit / Major Change:** Before finishing any task or commit, update this file:
>    - Compress newly completed milestones into **1 single summary line** under `Completed Milestones (Compressed)`.
>    - Move any verbose logs, superseded plans, or old debug notes into `legacy/YYYY-MM-DD_<topic>.md` instead of letting this file grow past **60 lines**.
>    - Update `Active Step` and `Next Action` so the next session starts immediately with zero guesswork.

## Target & Hardware Profile
- **Target:** *Outlast* (UE3, 64-bit Win PE `binaries/OLGame.exe` 32.63 MB, `ImageBase` `0x140000000`, `127,889` functions, `36` imported DLLs + 19 runtime DLLs).
- **Device:** realme P3 Pro 5G — Snapdragon 7s Gen 3 (4x Cortex-A720 + 4x A520), Adreno 810 GPU, 8 GB LPDDR4X UMA RAM, Android ARM64 (`arm64-v8a`).
- **Architecture:** **Path A (Pure Static Recompilation)** — Lift `x86_64` -> C++ -> native ARM64 `liboutlast.so` + `dxvk-native` Vulkan APK (zero live JIT; reads PC `CookedPCConsole` assets from `/sdcard/Download/Outlast/`).
- **Repo:** Private `Ayushraj11221/outlast-android-recomp` (heavy lifting & NDK builds run on GitHub Actions).

## Mobile Performance Rules (Enforce From Day One)
1. **Zero-Copy UMA:** Allocate dynamic vertex/index/uniform buffers in Vulkan `HOST_VISIBLE | DEVICE_LOCAL` unified memory; forbid PCIe-style staging copies.
2. **Adreno TBDR:** Use `VK_ATTACHMENT_LOAD_OP_DONT_CARE` / `STORE_OP_DONT_CARE` + `TRANSIENT_ATTACHMENT` on depth/stencil to stay inside on-chip GMEM.
3. **Zero Blocking Stalls:** Triple-buffer dynamic locks with `VkTimelineSemaphore`; never stall CPU threads on GPU `SyncWait` fences.
4. **Zero-Copy Streaming:** Back `kernel32` file I/O (`CreateFileW`/`ReadFile`) with read-only `mmap()` + `madvise(MADV_SEQUENTIAL)` to prevent `lmkd` OOM kills.
5. **ARM64 NEON & Core Affinity:** Compile with `-O3 -march=armv8.2-a+simd+fp16+dotprod`; pin GameThread/RenderThread to Cortex-A720 big cores.

## Completed Milestones (Compressed)
- **Phase 0:** Initialized repo, `.gitignore`, `target_info.txt`, and populated `binaries/` with `OLGame.exe` + 19 Win64 DLLs.
- **Phase 1:** Exported `127,889` functions & `36` DLL import tables (`ImageBase` `0x140000000`) via native Java Ghidra scripts to `build/olgame_symbols.json` (archived in `legacy/2026-12-08_phase1_symbols.md`).
- **Phase 2 (Scaffold):** Created `runtime/cpu_context.h` (`CPUContext`, `g_mem_base`, `g_func_table`), `lifter/pe_lifter.py` (Capstone+pefile sharded C++20 lifter), `shims/steam_api64_shim.cpp` (24 imports), and `shims/kernel32_shim.cpp` (`mmap` streaming + `clock_gettime` + Cortex-A720 affinity; notes in `legacy/2026-12-08_phase2_scaffold.md`).
- **Phase 2 (CI Workflow):** Added `.github/workflows/phase2-lift-compile.yml` to run `pe_lifter.py` (with `gh run download` fallback for `olgame-symbols`) and compile runtime, shims, and sample shards with Android NDK (`aarch64-linux-android28`).

## Active Step & Next Action
- **Active Step:** Phase 2 (Verification & Lifter Expansion) — Validate `phase2-lift-compile.yml` on GitHub Actions, then expand `pe_lifter.py` x86_64/SSE coverage and Win64 IAT/shim dispatch.
- **Next Action:** Push to trigger `phase2-lift-compile.yml`, inspect `phase2-build-summary`, and wire additional Win64 shims (`user32`, `winmm`, `msvcr100`) + `android-shell/app/src/main/cpp/CMakeLists.txt`.
