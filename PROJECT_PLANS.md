# Outlast Android Static Recomp — PROJECT_PLANS.md

> **MANDATORY AGENT PROTOCOL (`agy`):**
> 1. **Read First:** Read this file at the start of every task. **NEVER** read, dump, or inspect `binaries/*` locally (saves context/quota).
> 2. **Self-Prune After Every Commit / Major Change:** Before finishing any task or commit, update this file:
>    - Compress newly completed milestones into **1 single summary line** under `Completed Milestones (Compressed)`.
>    - Move any verbose logs, superseded plans, or old debug notes into `legacy/YYYY-MM-DD_<topic>.md` instead of letting this file grow past **60 lines**.
>    - Update `Active Step` and `Next Action` so the next session starts immediately with zero guesswork.

## Target & Hardware Profile
- **Target:** *Outlast* (Unreal Engine 3, 64-bit Windows PE `binaries/OLGame.exe` 32.63 MB + 19 Win64 runtime DLLs).
- **Device:** realme P3 Pro 5G — Snapdragon 7s Gen 3 (4x Cortex-A720 + 4x A520), Adreno 810 GPU, 8 GB LPDDR4X UMA RAM, Android ARM64 (`arm64-v8a`).
- **Architecture:** **Path A (Pure Static Recompilation)** — Lift `x86_64` -> C++ -> native ARM64 `liboutlast.so` + `dxvk-native` Vulkan APK (zero live JIT; reads PC `CookedPCConsole` assets from `/sdcard/Download/Outlast/`).
- **Repo:** Private `Ayushraj11221/outlast-android-recomp` (heavy builds/Ghidra run on GitHub Actions).

## Mobile Performance Rules (Enforce From Day One)
1. **Zero-Copy UMA:** Allocate dynamic vertex/index/uniform buffers in Vulkan `HOST_VISIBLE | DEVICE_LOCAL` unified memory; forbid PCIe-style staging copies.
2. **Adreno TBDR:** Use `VK_ATTACHMENT_LOAD_OP_DONT_CARE` / `STORE_OP_DONT_CARE` + `TRANSIENT_ATTACHMENT` on depth/stencil to stay inside on-chip GMEM.
3. **Zero Blocking Stalls:** Triple-buffer dynamic locks with `VkTimelineSemaphore`; never stall CPU threads on GPU `SyncWait` fences.
4. **Zero-Copy Streaming:** Back `kernel32` file I/O (`CreateFileW`/`ReadFile`) with read-only `mmap()` + `madvise(MADV_SEQUENTIAL)` to prevent `lmkd` OOM kills.
5. **ARM64 NEON & Core Affinity:** Compile with `-O3 -march=armv8.2-a+simd+fp16+dotprod`; pin GameThread/RenderThread to Cortex-A720 big cores.

## Completed Milestones (Compressed)
- **Phase 0:** Initialized repo, `.gitignore`, `target_info.txt`, and copied `Win64/OLGame.exe` + 19 shipping DLLs into `binaries/`.
- **Phase 1 (Workflow):** Built `lifter/export_symbols.py` (Jython 2.7), `lifter/fast_analysis.py` (disables OOM analyzers), `.github/workflows/phase1-analyze.yml` (`MAXMEM=12G`), and placeholder `android-shell/app/src/main/cpp/CMakeLists.txt`.

## Active Step & Next Action
- **Active Step:** Phase 1 Cloud Run (`phase1-analyze.yml` exporting `build/olgame_symbols.json`).
- **Next Action:** Record Phase 1 symbol/DLL counts here once green, then scaffold Phase 2 (`x86_64` -> C++ static lifter + indirect `vtable` jump dispatch table `g_func_table`).
