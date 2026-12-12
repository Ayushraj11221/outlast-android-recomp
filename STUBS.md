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
