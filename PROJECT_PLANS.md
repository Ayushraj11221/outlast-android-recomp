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
- **Phase 2 (Complete):** Tuned `pe_lifter.py` (`--shard-size 200`), `kernel32_shim.cpp` (`0x03`/`0x0C`/`0xF0` + ADPF), `xinput1_3_shim.cpp` (LRA haptics), and verified `liboutlast_sample.so` (804K) on Run #3.
- **Phase 3 (Full Lift & Shims):** Scoped `phase1-analyze.yml` to `workflow_dispatch`, added non-graphics shims (`msvcr100`/`msvcp100`/`user32`/`imm32`/`win32_misc`/`network_offline`/`media_audio`), updated `pe_lifter.py` to emit `runtime/func_table_init.cpp`, and added 4-group matrix `phase3-full-compile.yml` linking `liboutlast_core.so`.
- **Phase 4 (Adreno 810 Vulkan Graphics):** Scoped `phase2-lift-compile.yml` & `phase3-full-compile.yml` to `workflow_dispatch`; added `shims/dxvk_adreno_backend.{h,cpp}` & `shims/graphics_vulkan_shim.cpp` (D3D9/D3D11/DXGI/D3DCOMPILER_43/D3DX9_43/D3DX11_43/GDI32) with UMA buffers, TBDR GMEM transient passes, 120Hz `MAILBOX`+`VkTimelineSemaphore`, and `.github/workflows/phase4-vulkan-build.yml` (passed in 38s).
- **Phase 5 (Android Shell & APK):** Scoped `phase4-vulkan-build.yml` to `workflow_dispatch`; created reusable `android-shell/` (`game_entry.h` 4-hook C ABI, `outlast_entry.cpp`, `MainActivity.kt` with Turnip/Adreno driver selector + 120Hz + KB/M + touch overlay, `HapticsBridge.kt` LRA primitives, Gradle project) and `.github/workflows/phase5-apk-build.yml` linking `liboutlast.so` into `Outlast-Android-Recomp-v0.1.apk`.

- **Phase 5 (`repz ret` & Loader Shims):** Fixed `repz ret` in `pe_lifter.py` (eliminating `0xc0000409` `__report_gsfailure`), added `LoadLibrary*`/`RtlCapture*`/`UnhandledExceptionFilter` to `kernel32_shim.cpp`, and reached UE3's assertion formatter (`_vsnwprintf_s` -> `DBGHELP`).

- **Phase 5 (8 MiB Stack & Shim Logging):** Expanded guest stack to 8 MiB with `PROT_NONE` guard page in `outlast_entry.cpp`, added `trace_shim_msg`/`utf16_to_utf8` in `shim_registry.h`, and logged `_vsnwprintf_s`/`_vsnprintf_s`/`OutputDebugString*`/`MessageBox*` to `iat_trace.log`.

- **Phase 5 (Printf/LoadLibrary Logging & Path Fix):** Implemented all printf variants (`_vsnwprintf*`, `_vsnprintf*`, `vswprintf_s`, `swprintf_s`, `sprintf*`) + `LoadLibraryA/W` logging to `iat_trace.log`, zeroed `BackTrace[0]` in `RtlCaptureStackBackTrace`, and stripped duplicate `Outlast/` prefix in `utf16_to_posix_path`.

- **Phase 5 (CI Shard Cache Fix):** Fixed `.github/workflows/phase5-apk-build.yml` `check-cache` to scan 30 runs, match `lifter/`+`cpu_context.h` tree hash, bump retention to 7d, and verify `sub_0000000141219c20` `return;` before linking.

- **Phase 5 (Win64 UTF-16 `char16_t` ABI):** Added `shims/win64_abi.h` (`char16_t` marshaling, UTF-8/UTF-16 converters), migrated `msvcr100_shim.cpp` wide string/printf shims to `char16_t`, and zeroed the full `BackTrace` buffer in `RtlCaptureStackBackTrace`.

## Active Step & Next Action
- **Active Step:** Phase 5 (`VirtualAlloc` 64 KiB Alignment & `memset`/`RtlCaptureStackBackTrace` Guards) — Aligned `VirtualAlloc` `mmap` blocks to 64 KiB (`0x10000`) in `shims/kernel32_shim.cpp` for UE3 `FMallocBinned` pool lookups, guarded `crt_memset`/`crt_memcpy`/`crt_memmove` against null/negative lengths in `shims/msvcr100_shim.cpp`, and guarded negative `frames_to_capture` in `RtlCaptureStackBackTrace` (`lifter/` untouched).
- **Next Action:** Monitor `phase5-apk-build.yml` (~2m cached build), install the APK, and inspect `/sdcard/Outlast/iat_trace.log`.
