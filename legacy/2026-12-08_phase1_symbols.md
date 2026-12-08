# Phase 1 Ghidra Analysis Archive (2026-12-08)
- **ImageBase:** `0x140000000` | **Functions:** `127,889` | **Imported DLLs:** `36`
- **Key DLL Import Counts:** `MSVCR100.DLL` (170), `KERNEL32.DLL` (133), `USER32.DLL` (95), `NVTT_64.DLL` (25), `WSOCK32.DLL` (25), `STEAM_API64.DLL` (24), `IMM32.DLL` (21), `BINKW64.DLL` (19), `GDI32.DLL` (18), `WININET.DLL` (14), `DBGHELP.DLL` (12), `OLE32.DLL` (10), `LIBVORBISFILE_64.DLL` (7), `ADVAPI32.DLL` (7), `D3DX9_43.DLL` (6), `OPENGL32.DLL` (5), `PHYSXLOADER64.DLL` (5), `D3D9.DLL` (4), `D3D11.DLL` (1), `DXGI.DLL` (1), `XINPUT1_3.DLL` (2), `X3DAUDIO1_7.DLL` (2).
- **Workflow:** `lifter/FastAnalysis.java` + `lifter/ExportSymbols.java` (`MAXMEM=12G`) succeeded in 8m 27s; artifact `build/olgame_symbols.json` downloaded locally (gitignored).
