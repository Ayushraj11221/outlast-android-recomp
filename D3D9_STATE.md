# D3D9_STATE: a stateful IDirect3DDevice9 layer

Before this change almost every device method was `stub_counted<I>`: it returned
`S_OK` and wrote nothing. The game then read back whatever was in its own buffer
(for example an uninitialised `D3DVIEWPORT9`), and the render thread could loop
on those values. This layer keeps the device state and answers the `Get*`
methods from it.

Files:

| File | Role |
| --- | --- |
| `shims/d3d9_state.h` | handler declarations, the small `state_thunk`/`state_method` helpers |
| `shims/d3d9_state.cpp` | all state storage, every Set/Get handler, state block objects, counters |
| `shims/graphics_vulkan_shim.cpp` | only the `d3d9_create_device` vtable builder (plus one `#include`) |
| `android-shell/app/src/main/cpp/outlast_entry.cpp` | two lines: dump the state counters in the stall block |
| `tools/d3d9_state_test/d3d9_state_test.cpp` | host test with fake guest memory (109 checks) |

No Vulkan code is involved. The layer only reads and writes guest memory.

## Design

* One `StateData` struct holds everything (about 70 KB): 512 transforms, 210
  render states, 256 lights, 16 streams, 20 texture slots, 20 sampler slots,
  256/224 shader float registers and so on. It is a function-local static, built
  once with the D3D9 power-on defaults.
* One `std::mutex` inside `DeviceState` protects it. Every handler locks it,
  copies memory, and unlocks. No handler calls guest code or the Vulkan backend
  while it holds the lock.
* `apply_state(lambda)` runs the lambda on the live state, and also on the
  recording state block while `BeginStateBlock` is active. `read_state(lambda)`
  is the const read path used by every `Get*`.
* Out-of-range index or a null out pointer returns `D3DERR_INVALIDCALL`
  (`0x8876086C`) and writes nothing, so a bad guest call cannot crash the shim.
* Each handler bumps `g_slot_calls[slot]` (a `std::atomic<uint32_t>`).
  `outlast_dump_d3d_state_calls()` prints the non-zero slots as one
  `[D3DSTATE]` trace line. The old `outlast_dump_d3d_calls()` still works.

### Calling convention used

The shim receives the guest registers directly, so a method handler reads
`rcx` = this, `rdx`/`r8`/`r9` = args 1..3, and arg4 at `[rsp+0x28]`, arg5 at
`[rsp+0x30]` (helper `stack_arg(ctx, i)`). The `com_method<>` thunk pops the
return address after the handler returns, exactly like the older handlers.
Float arguments arrive in `xmm` in their own order: `SetNPatchMode` has one
float argument, so it reads `xmm[0].f32[0]`, and `GetNPatchMode` writes
`xmm[0].f32[0]`.

### State blocks

`IDirect3DStateBlock9` objects get their own vtable (built in `d3d9_state.cpp`
through `state_method<&fn>()`):

| Slot | Method | Behaviour |
| --- | --- | --- |
| 0 | QueryInterface | writes `this` back |
| 1 | AddRef | `++ref` |
| 2 | Release | `--ref` |
| 3 | GetDevice | writes the device pointer captured at creation |
| 4 | Capture | copies the live state into the block |
| 5 | Apply | copies the block state into the live state |

* `CreateStateBlock(type)` (slot 59) captures at once: `D3DSBT_ALL` (1) captures
  vertex, pixel and common sections, `D3DSBT_VERTEXSTATE` (3) captures the
  vertex section only, `D3DSBT_PIXELSTATE` (2) the pixel section only.
* `BeginStateBlock` (slot 60) creates a block in recording mode. Every `Set*`
  call then also writes into that block's capture set. `EndStateBlock` (slot 61)
  stops recording and hands the block out.
* Sections: vertex = transforms, streams, stream freq, index buffer, vertex
  declaration, FVF, vertex shader, VS constants, software vertex processing,
  NPatch mode. Pixel = textures, texture stage states, sampler states, pixel
  shader, PS constants. Common = render states, material, lights, light enable,
  clip planes, viewport, scissor, clip status. `D3DSBT_ALL` covers all three;
  the other two types cover only their own section, so a VERTEXSTATE block does
  not restore render states.
* Slots 59 and 61 now point at the new handlers instead of the old
  `make_blob` versions (allowed by the "unless noted below" clause). Their
  HRESULT and out-parameter shape is unchanged; they only do more.
* A state block object is about 70 KB, the size of the state it can capture.

## Defaults used

Render states (index is the D3D9 header value):

| Index | State | Default |
| --- | --- | --- |
| 7 | D3DRS_ZENABLE | 1 (D3DZB_TRUE) |
| 8 | D3DRS_FILLMODE | 3 (SOLID) |
| 9 | D3DRS_SHADEMODE | 2 (GOURAUD) |
| 14 | D3DRS_ZWRITEENABLE | 1 (TRUE) |
| 15 | D3DRS_ALPHATESTENABLE | 0 |
| 16 | D3DRS_LASTPIXEL | 1 |
| 19 | D3DRS_SRCBLEND | 2 (ONE) |
| 20 | D3DRS_DESTBLEND | 1 (ZERO) |
| 22 | D3DRS_CULLMODE | 3 (CCW) |
| 23 | D3DRS_ZFUNC | 4 (LESSEQUAL) |
| 24 | D3DRS_ALPHAREF | 0 |
| 25 | D3DRS_ALPHAFUNC | 8 (ALWAYS) |
| 26 | D3DRS_DITHERENABLE | 0 |
| 27 | D3DRS_ALPHABLENDENABLE | 0 |
| 28 | D3DRS_FOGENABLE | 0 |
| 29 | D3DRS_SPECULARENABLE | 0 |
| 52 | D3DRS_STENCILENABLE | 0 |
| 53/54/55 | D3DRS_STENCILFAIL/ZFAIL/PASS | 1 (KEEP) |
| 56 | D3DRS_STENCILFUNC | 8 (ALWAYS) |
| 57 | D3DRS_STENCILREF | 0 |
| 58/59 | D3DRS_STENCILMASK/WRITEMASK | 0xFFFFFFFF |
| 60 | D3DRS_TEXTUREFACTOR | 0xFFFFFFFF |
| 136 | D3DRS_CLIPPING | 1 (TRUE) |
| 137 | D3DRS_LIGHTING | 1 (TRUE) |
| 139 | D3DRS_AMBIENT | 0 |
| 141 | D3DRS_COLORVERTEX | 1 |
| 142 | D3DRS_LOCALVIEWER | 1 |
| 143 | D3DRS_NORMALIZENORMALS | 0 |
| 145 | D3DRS_DIFFUSEMATERIALSOURCE | 1 |
| 146 | D3DRS_SPECULARMATERIALSOURCE | 2 |
| 147/148 | D3DRS_AMBIENT/EMISSIVEMATERIALSOURCE | 0 |
| 151 | D3DRS_VERTEXBLEND | 0 |
| 152 | D3DRS_CLIPPLANEENABLE | 0 |
| 154 | D3DRS_POINTSIZE | 1.0f |
| 155 | D3DRS_POINTSIZE_MIN | 1.0f |
| 156/157 | D3DRS_POINTSPRITEENABLE/SCALEENABLE | 0 |
| 158 | D3DRS_POINTSCALE_A | 1.0f |
| 159/160 | D3DRS_POINTSCALE_B/C | 0.0f |
| 161 | D3DRS_MULTISAMPLEANTIALIAS | 1 |
| 162 | D3DRS_MULTISAMPLEMASK | 0xFFFFFFFF |
| 163 | D3DRS_PATCHEDGESTYLE | 0 |
| 166 | D3DRS_POINTSIZE_MAX | 64.0f |
| 167 | D3DRS_INDEXEDVERTEXBLENDENABLE | 0 |
| 168 | D3DRS_COLORWRITEENABLE | 0xF |
| 170 | D3DRS_TWEENFACTOR | 0 |
| 171 | D3DRS_BLENDOP | 1 (ADD) |
| 174 | D3DRS_SCISSORTESTENABLE | 0 |
| 175 | D3DRS_SLOPESCALEDEPTHBIAS | 0.0f |
| 176 | D3DRS_ANTIALIASEDLINEENABLE | 0 |
| 195 | D3DRS_DEPTHBIAS | 0.0f |

All other render states start at 0.

Sampler states (each of the 20 slots):

| Type | State | Default |
| --- | --- | --- |
| 1/2/3 | ADDRESSU/V/W | 1 (WRAP) |
| 4 | BORDERCOLOR | 0 |
| 5 | MAGFILTER | 1 (POINT) |
| 6 | MINFILTER | 1 (POINT) |
| 7 | MIPFILTER | 0 (NONE) |
| 8 | MIPMAPLODBIAS | 0.0f |
| 9 | MAXMIPLEVEL | 0 |
| 10 | MAXANISOTROPY | 1 |

Other state: transforms identity, viewport 0,0,1920,1080, 0.0, 1.0, scissor
0,0,1920,1080, software vertex processing off, NPatch mode 0, lights disabled.
`GetDisplayMode` reports 1920x1080 at 60 Hz, `D3DFMT_X8R8G8B8` (22).
`GetAvailableTextureMem` returns 1 GiB as a plain number in `rax`.

## Usage evidence

Command:

```
llvm-objdump -d --x86-asm-syntax=intel --no-show-raw-insn binaries/OLGame.exe \
  | grep -E '^\s*[0-9a-f]+:\s+(call|jmp)[a-z]*\s+qword ptr \[r[a-z0-9]+ \+ '
```

56595 `call`/`jmp` instructions use `[reg + constant]`. 38184 of them have an
offset that is a multiple of 8 and below `0x3B8`, spread over 118 of the 119
slots. This is noisy: an offset like `[rax+0x50]` may come from another class
whose vtable happens to line up, so treat the numbers as a hint only.

The 25 most used slots:

| Slot | Hits | Method | Status |
| --- | --- | --- | --- |
| 1 | 4946 | AddRef | existing |
| 12 | 3708 | ShowCursor | **new** (returns 0) |
| 2 | 3057 | Release | existing |
| 10 | 2881 | SetCursorProperties | **new** |
| 5 | 1469 | EvictManagedResources | **new** |
| 4 | 1433 | GetAvailableTextureMem | **new** (1 GiB) |
| 3 | 1358 | TestCooperativeLevel | **new** (S_OK) |
| 6 | 988 | GetDirect3D | existing |
| 9 | 966 | GetCreationParameters | TODO next |
| 14 | 927 | GetSwapChain | existing |
| 11 | 926 | SetCursorPosition | **new** |
| 67 | 808 | SetTextureStageState | **new** |
| 7 | 656 | GetDeviceCaps | existing (full D3DCAPS9 provider kept) |
| 52 | 546 | GetLight | **new** |
| 8 | 543 | GetDisplayMode | **new** |
| 13 | 485 | CreateAdditionalSwapChain | existing |
| 76 | 452 | GetScissorRect | **new** |
| 15 | 434 | GetNumberOfSwapChains | TODO next |
| 79 | 381 | SetNPatchMode | **new** |
| 80 | 343 | GetNPatchMode | **new** |
| 84 | 316 | DrawIndexedPrimitiveUP | Draw*, handled elsewhere (still a stub) |
| 17 | 313 | Present | existing |
| 99 | 296 | SetVertexShaderConstantB | **new** |
| 81 | 242 | DrawPrimitive | Draw*, handled elsewhere (still a stub) |
| 83 | 241 | DrawPrimitiveUP | Draw*, handled elsewhere (still a stub) |

Every slot in the list is therefore implemented now, handled elsewhere, or in
the TODO list below.

Full hit counts for reference (slot=count):
1=4946 2=3057 3=1358 4=1433 5=1469 6=988 7=656 8=543 9=966 10=2881 11=926
12=3708 13=485 14=927 15=434 16=233 17=313 18=215 19=202 20=230 21=230 22=163
23=157 24=168 25=151 26=117 27=100 28=68 29=142 30=225 31=48 32=70 33=82 34=55
35=103 36=50 37=86 38=87 39=78 40=47 41=127 42=26 43=52 44=31 45=25 46=51 47=25
48=39 49=33 50=42 51=153 52=546 53=82 54=64 55=92 56=59 57=212 58=169 59=238
60=178 61=127 62=44 63=18 64=23 65=101 66=46 67=808 68=98 69=34 70=24 71=15
72=30 73=18 74=43 75=35 76=452 77=219 78=229 79=381 80=343 81=242 82=234 83=241
84=316 85=150 86=227 87=139 88=190 89=118 90=179 91=231 92=87 93=132 94=176
95=207 96=226 97=66 98=87 99=296 100=55 101=85 102=88 103=158 104=56 105=66
106=90 107=50 108=41 109=59 110=44 111=91 112=40 113=65 114=22 115=22 116=19
117=20 118=40

## Implemented in this change

Slots 3, 4, 5, 8, 10, 11, 12, 20, 44-58, 59-70, 75-80, 87-114 (Set/Get pairs),
plus 60 (new), 59/61 (replaced), 62/63, 64/65, 66/67, 68/69, 70, 75/76, 77/78,
79/80, 87-90, 92-99, 100-105, 107-114.

## TODO next

* 9 `GetCreationParameters`: fill a `D3DDEVICE_CREATION_PARAMETERS` (AdapterOrdinal,
  DeviceType, hFocusWindow, BehaviorFlags).
* 15 `GetNumberOfSwapChains`: return 1.
* 19 `GetRasterStatus`: `D3DRASTERSTATUS` { InVBlank, ScanLine }.
* 16 `Reset`: clear the state back to the defaults.
* 30-35 (`UpdateSurface`, `UpdateTexture`, `GetRenderTargetData`,
  `GetFrontBufferData`, `StretchRect`, `ColorFill`): surface copies are still
  no-ops.
* 71-74 palette entries.
* 81-85 draw calls: still `stub_counted`, they need the DXVK path.
* 115-117 patches, 118 queries are created but do not measure anything.

Not in the requested list, so left as they were: 0, 1, 2, 6, 13, 14, 17, 18,
23-29, 36-43, 59/61 (replaced as described), 86, 91, 106, 118.

## Tests

`tools/d3d9_state_test/d3d9_state_test.cpp` fakes guest memory like
`tools/eh_throw_test`: a host buffer becomes `g_mem_base`, so `OL_IMAGE_BASE + off`
is a guest address. It checks the defaults, every Set/Get round trip, shader
constants with a start register above 0 and more than one register, out-of-range
indices (must return `D3DERR_INVALIDCALL` and not crash), `MultiplyTransform`,
state block record/capture/apply through the block's own vtable, and two threads
hammering `SetRenderState`/`GetRenderState`.

```
clang++ -std=c++20 -U__ANDROID__ -Ishims -Iruntime -Wall -Wextra -Werror -pthread \
  tools/d3d9_state_test/d3d9_state_test.cpp shims/d3d9_state.cpp \
  -o build/d3d9_state_test && ./build/d3d9_state_test
```

Result: `109 passed, 0 failed`. `-U__ANDROID__` is only needed on a host whose
compiler predefines `__ANDROID__` (Termux), because `shim_registry.h` would then
want `__android_log_print`.

## Mistakes found in the review pass

Two argument mistakes were found by re-reading the diff against the Win64
rules and are fixed in a follow-up commit:

* `SetStreamSource` read `Stride` from `[rsp+0x30]`. It is argument 4, so it
  belongs at `[rsp+0x28]` (`stack_arg(ctx, 0)`). The test now puts it there.
* `SetNPatchMode` read the float from `xmm[1]`. A float argument uses its own
  register order, so the first one is `xmm[0]`.

## Unsure items

* `graphics_vulkan_shim.cpp` needs Vulkan headers that are not installed on the
  build machine, so it was only read, not compiled. CI is its first full compile.
* `D3DVIEWPORT9` is 24 bytes in the real `d3d9.h` (X, Y, Width, Height, MinZ,
  MaxZ with MinZ/MaxZ as float). The task text said 28; the code writes 24 and
  the test checks offsets 0..20. If the engine ever reads byte 24 of that
  struct, this is where to look.
* `SetTexture` only stores the guest pointer. It takes no reference. If the
  engine releases a texture and then compares `GetTexture` with the released
  pointer, the pointer is stale but still equal, which is what UE3 checks.
* A state block holds a full 70 KB snapshot. A game that creates hundreds of
  blocks would use a lot of memory. UE3 creates only a few.
* `D3DERR_DEVICELOST` is never returned: `TestCooperativeLevel` always says
  `S_OK`, because the shim has no device-lost condition.
* The state `Set*` handlers copy the recorded state block snapshot while holding
  the mutex, so a guest thread that records and another that renders take turns.
  That is intended, but it is a new lock the old code did not have.
