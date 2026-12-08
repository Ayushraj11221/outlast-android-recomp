# Phase 2 Foundation Scaffold Notes (2026-12-08)

## Components Implemented
1. **`runtime/cpu_context.h`**
   - `CPUContext`: 16x 64-bit GPRs, `rip`, `rflags`, scalar condition flags (`cf`, `zf`, `sf`, `of`, `pf`, `df`), `mxcsr`, `gs_base`/`fs_base`, and 16x `alignas(16)` `XMMReg`s.
   - `g_mem_base` / `init_virtual_memory()`: `mmap`s 64 MiB flat virtual space for `OLGame.exe` sections at `OL_IMAGE_BASE` (`0x140000000`), with `mem_translate()` passing through native heap/stack pointers.
   - `g_func_table`: 262,144-slot open-addressed hash table (`FuncDispatchTable`) for O(1) zero-allocation UE3 vtable / indirect call dispatch.

2. **`lifter/pe_lifter.py`**
   - Uses `pefile` (`fast_load=True`) + `capstone` (`CS_ARCH_X86`, `CS_MODE_64`) with `build/olgame_symbols.json` function boundaries.
   - Emits `lifter/out/lifted_decls.h`, sharded `lifter/out/shard_XXXX.cpp` (default 500 functions/shard), and `lifter/out/func_table_init.cpp`.

3. **`shims/steam_api64_shim.cpp` & `shims/kernel32_shim.cpp`**
   - `steam_api64_shim.cpp`: Stubs all 24 `STEAM_API64.DLL` imports with dummy interface vtables.
   - `kernel32_shim.cpp`: `mmap(..., PROT_READ, MAP_PRIVATE)` + `madvise(MADV_SEQUENTIAL)` for `CreateFileW`/`ReadFile`, `clock_gettime(CLOCK_MONOTONIC)` for `QueryPerformanceCounter`/`GetTickCount`, and `sched_setaffinity` (Cortex-A720 big cores `0xF0`) for `SetThreadAffinityMask`.
