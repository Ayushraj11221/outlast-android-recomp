# D3D9_RESOURCES: real Direct3D9 resource objects

Before this change every `Create*` call made a small fake object whose methods
were `S_OK` stubs. `Lock` gave back no memory, `GetDesc` wrote zeros, so the
game could not upload a single vertex or texel.

This change adds `shims/d3d9_resources.h` and `shims/d3d9_resources.cpp`: real
objects backed by host memory. Guest memory above the PE image is host memory
in this project, so a host buffer address is a valid guest pointer. `Lock`
therefore returns a pointer into a real buffer, and `Unlock` only clears a flag
and bumps a dirty counter.

| File | Role |
| --- | --- |
| `shims/d3d9_resources.h` | handler declarations, `res_thunk`/`res_method`, renderer accessors |
| `shims/d3d9_resources.cpp` | every object, its vtable, the copy operations, counters |
| `shims/graphics_vulkan_shim.cpp` | only the `d3d9_create_device` vtable builder, plus one `#include`; the old fake create handlers and their helpers are deleted |
| `android-shell/app/src/main/cpp/outlast_entry.cpp` | one `extern` line and two `outlast_dump_d3d_res_calls()` calls |
| `tools/d3d9_res_test/d3d9_res_test.cpp` | host test (209 checks) |

No Vulkan code is involved.

## Design

* One host struct `Resource` per object. Its **first member is the vtable
  pointer**, because the guest reads `[object + 0]`. The object address is
  handed to the guest unchanged (`write_u64(out, (uint64_t)object)`).
* One allocation per object, made with `posix_memalign(16)`, shared by all mip
  levels and all cube faces. Level offsets and pitches are computed once at
  creation (`layout_levels`). Volume textures also use a per-level depth.
* A surface from `GetSurfaceLevel` / `GetCubeMapSurface` / `GetVolumeLevel` is a
  small object that **aliases** the parent's buffer: it holds the same
  `shared_ptr<Storage>` and a byte offset. It takes a reference on the parent,
  so the texture stays alive while a surface is out.
* A global `std::unordered_map<uint64_t, Resource*>` registry maps the pointer
  the guest holds to the object. Every method looks the pointer up; an unknown
  pointer returns `D3DERR_INVALIDCALL` and is never dereferenced.
* One `std::mutex` per object protects the lock flag and the private-data map.
  No handler calls out to other code while holding a lock.
* Reference count is `std::atomic<uint32_t>`. `Release` to zero erases the
  object from the registry and deletes it. A double `Release` is safe: the
  second lookup misses.
* Every offset and size check uses `in_bounds()` against the buffer that the
  object really owns. All arithmetic is 64-bit and bounded by the 16384 px and
  256 MiB limits, so it cannot overflow.
* Bad arguments (null out pointer, zero size, level or face out of range, rect
  outside the surface, a lock past the end of a buffer) return
  `D3DERR_INVALIDCALL` (`0x8876086C`) and write nothing.
* Each handler bumps an atomic slot counter. `outlast_dump_d3d_res_calls()`
  writes one `[D3DRES]` line with the create counts per type, the total bytes
  allocated and total calls.

### Calling convention

Same as the other shims: `rcx` = this, `rdx`/`r8`/`r9` = args 1..3, arg4 at
`[rsp+0x28]`, arg5 `[rsp+0x30]`, arg6 `[rsp+0x38]`, arg7 `[rsp+0x40]`,
arg8 `[rsp+0x48]` (helper `stack_arg`). The thunk pops the return address after
the handler returns. HRESULT goes to `ctx->rax`.

Create signatures were checked against `d3d9.h`, because the out pointer is not
always the same argument:

| Slot | Method | Out pointer |
| --- | --- | --- |
| 23 | CreateTexture(W,H,Levels,Usage,Format,Pool,**ppTexture**,pShared) | arg7 `[rsp+0x40]` |
| 24 | CreateVolumeTexture(W,H,D,Levels,Usage,Format,Pool,**ppTexture**,pShared) | arg8 `[rsp+0x48]` |
| 25 | CreateCubeTexture(Edge,Levels,Usage,Format,Pool,**ppCube**,pShared) | arg6 `[rsp+0x38]` |
| 26 | CreateVertexBuffer(Length,Usage,FVF,Pool,**ppVB**,pShared) | arg5 `[rsp+0x30]` |
| 27 | CreateIndexBuffer(Length,Usage,Format,Pool,**ppIB**,pShared) | arg5 `[rsp+0x30]` |
| 28 | CreateRenderTarget(W,H,Format,MS,Quality,Lockable,**ppSurface**,pShared) | arg7 `[rsp+0x40]` |
| 29 | CreateDepthStencilSurface(W,H,Format,MS,Quality,Discard,**ppSurface**,pShared) | arg7 `[rsp+0x40]` |
| 36 | CreateOffscreenPlainSurface(W,H,Format,Pool,**ppSurface**,pShared) | arg5 `[rsp+0x30]` |
| 86 | CreateVertexDeclaration(pElements,**ppDecl**) | `rdx`/`r8` |
| 91 | CreateVertexShader(pFunction,**ppShader**) | `rdx`/`r8` |
| 106 | CreatePixelShader(pFunction,**ppShader**) | `rdx`/`r8` |

## Struct sizes (checked against d3d9.h for a 64-bit guest)

| Struct | Size | Layout used |
| --- | --- | --- |
| `D3DLOCKED_RECT` | 16 | `int Pitch` @0, 4 bytes pad, `void* pBits` @8 |
| `D3DLOCKED_BOX` | 16 | `int RowPitch` @0, `int SlicePitch` @4, `void* pBits` @8 |
| `D3DSURFACE_DESC` | 32 | Format@0, Type@4, Usage@8, Pool@12, MultiSampleType@16, MultiSampleQuality@20, Width@24, Height@28 |
| `D3DVOLUME_DESC` | 28 | Format@0, Type@4, Usage@8, Pool@12, Width@16, Height@20, Depth@24 |
| `D3DVERTEXBUFFER_DESC` | 24 | Format@0, Type@4, Usage@8, Pool@12, Size@16, FVF@20 |
| `D3DINDEXBUFFER_DESC` | 20 | Format@0, Type@4, Usage@8, Pool@12, Size@16 |
| `D3DBOX` | 24 | Left,Top,Right,Bottom,Front,Back (u32 each) |
| `D3DVERTEXELEMENT9` | 8 | Stream(WORD)@0, Offset(WORD)@2, Type(BYTE)@4, Method@5, Usage@6, UsageIndex@7 |

These match the sizes in the task text. No correction was needed there.

## Format table

`bytes_per_block` is bytes per pixel for linear formats, or bytes per 4x4 block
for the block formats. `block_w`/`block_h` are 4 for block formats, else 1.

| Format | Value | bpp / block |
| --- | --- | --- |
| R8G8B8 | 20 | 3 |
| A8R8G8B8 | 21 | 4 |
| X8R8G8B8 | 22 | 4 |
| R5G6B5 | 23 | 2 |
| X1R5G5B5 | 24 | 2 |
| A1R5G5B5 | 25 | 2 |
| A4R4G4B4 | 26 | 2 |
| R3G3B2 | 27 | 1 |
| A8 | 28 | 1 |
| A8R3G3B2 | 29 | 2 |
| X4R4G4B4 | 30 | 2 |
| A2B10G10R10 | 31 | 4 |
| A8B8G8R8 | 32 | 4 |
| X8B8G8R8 | 33 | 4 |
| G16R16 | 34 | 4 |
| A2R10G10B10 | 35 | 4 |
| A16B16G16R16 | 36 | 8 |
| A8P8 | 40 | 2 |
| P8 | 41 | 1 |
| L8 | 50 | 1 |
| A8L8 | 51 | 2 |
| A4L4 | 52 | 1 |
| V8U8 | 60 | 2 |
| L6V5U5 | 61 | 2 |
| X8L8V8U8 | 62 | 4 |
| Q8W8V8U8 | 63 | 4 |
| V16U16 | 64 | 4 |
| A2W10V10U10 | 67 | 4 |
| D16_LOCKABLE | 70 | 2 |
| D32 | 71 | 4 |
| D15S1 | 73 | 2 |
| D24S8 | 75 | 4 |
| D24X8 | 77 | 4 |
| D24X4S4 | 79 | 4 |
| D16 | 80 | 2 |
| L16 | 81 | 2 |
| D32F_LOCKABLE | 82 | 4 |
| D24FS8 | 83 | 4 |
| D32_LOCKABLE | 84 | 4 |
| S8_LOCKABLE | 85 | 1 |
| Q16W16V16U16 | 110 | 8 |
| R16F | 111 | 2 |
| G16R16F | 112 | 4 |
| A16B16G16R16F | 113 | 8 |
| R32F | 114 | 4 |
| G32R32F | 115 | 8 |
| A32B32G32R32F | 116 | 16 |
| DXT1 / ATI1 | 0x31545844 / 0x31495441 | 8 per 4x4 block |
| DXT2..DXT5 / ATI2 | 0x32545844..0x35545844 / 0x32495441 | 16 per 4x4 block |
| INTZ | 0x5A544E49 | 4 |
| NULL | 0x4C4C554E | 0 (no storage) |
| anything else | | 4, logged once |

Pitch: linear = `width * bpp`; block = `((width + 3) / 4) * block_bytes`.
Rows: linear = `height`; block = `(height + 3) / 4`.
Level size = `pitch * rows * depth`, and `width/height/depth` halve with
`max(1, v >> level)`.

Examples checked by the test: 256x256 DXT1 level 0 = pitch 512, size 32768;
level 8 (1x1) of that chain = pitch 8, size 8; 256x256 A8R8G8B8 = pitch 1024,
size 262144; 8x8x8 A8R8G8B8 volume level = 2048.

## Vtables

All slots not listed are `S_OK` stubs. `QueryInterface` writes `this` back
(same as the old shim); it does not AddRef.

| Object | Slots |
| --- | --- |
| All | 0 QueryInterface, 1 AddRef, 2 Release, 3 GetDevice, 4 SetPrivateData, 5 GetPrivateData, 6 FreePrivateData, 7 SetPriority, 8 GetPriority, 9 PreLoad, 10 GetType |
| Texture2D | 11 SetLOD, 12 GetLOD, 13 GetLevelCount, 14 SetAutoGenFilterType, 15 GetAutoGenFilterType, 16 GenerateMipSubLevels, 17 GetLevelDesc, 18 GetSurfaceLevel, 19 LockRect, 20 UnlockRect, 21 AddDirtyRect |
| CubeTexture | same, but 18 GetCubeMapSurface and 19 LockRect(FaceType, Level, ...) |
| VolumeTexture | same, but 17 GetLevelDesc (volume desc), 18 GetVolumeLevel, 19 LockBox, 20 UnlockBox, 21 AddDirtyBox |
| Vertex/IndexBuffer | 11 Lock, 12 Unlock, 13 GetDesc |
| Surface | 11 GetContainer, 12 GetDesc, 13 LockRect, 14 UnlockRect, 15 GetDC, 16 ReleaseDC |
| Volume9 | 7 GetContainer, 8 GetDesc, 9 LockBox, 10 UnlockBox (d3d9.h order) |
| VertexShader / PixelShader | 3 GetDevice, 4 GetFunction |
| VertexDeclaration | 3 GetDevice, 4 GetDeclaration |

## Behaviours

* `GetSurfaceLevel` returns an aliasing object. A write through its `LockRect`
  is visible through the texture's `LockRect`, and the reverse. Releasing the
  texture while the surface is alive keeps the texture object and its buffer
  alive; releasing the last surface drops it.
* `GetContainer` writes the owning texture (and AddRefs it) for a level
  surface, or the device pointer for a standalone surface.
* `GetLevelDesc` on a cube writes Type = 5; on a volume texture it writes a
  `D3DVOLUME_DESC` with Type = 4.
* `GetFunction` / `GetDeclaration`: null data writes the size in *pSize*. A
  buffer that is too small returns `D3DERR_MOREDATA` (`0x88760869`) and writes
  nothing, like D3D9. A successful call writes the copied size.
* Shader bytecode is copied up to and including the `0x0000FFFF` end token, one
  DWORD at a time, cap 1 MiB. The version DWORD is kept. The hash is FNV-1a 64
  over the copied bytes.
* A vertex declaration copies `D3DVERTEXELEMENT9` entries (8 bytes each) until
  the entry whose first byte is `0xFF`, cap 64 entries.
* `SetRenderTarget` / `SetDepthStencilSurface` store the pointer the guest
  passed, including pointers we do not own (the old back buffer object from
  slot 18 is still a shim object). `GetRenderTarget` returns it with an AddRef
  when we own it. With no render target set, `GetRenderTarget` lazily creates
  one 1280x720 A8R8G8B8 surface, like the old code did.
* `UpdateSurface` copies the requested rect to the destination point, clipped
  to the destination surface. It handles block formats by block rows.
* `UpdateTexture` copies every face and level down to the smaller of the two
  chains, row by row when the pitches differ.
* `GetRenderTargetData` copies level 0 rows, clipped to the smaller of the two.
* `StretchRect` copies rows when the format and the rect size are equal; for
  equal linear formats of 1..4 bytes per pixel it does a nearest-neighbour
  scale for other sizes. Everything else is an `S_OK` no-op, logged once.
* `ColorFill` fills the rect (or the whole surface) with the colour DWORD for 1,
  2 and 4 byte-per-pixel formats. Block formats are an `S_OK` no-op.
* `Unlock*` and every write path bump the object's `dirty` counter so the
  future renderer can tell what changed.

## Renderer accessor API

```cpp
namespace outlast::shims::d3d9res {

FormatInfo format_info(uint32_t format) noexcept;

bool lookup(uint64_t object_va, ResourceView* out) noexcept;   // false if unknown
uint32_t level_pitch(uint64_t object_va, uint32_t face, uint32_t level) noexcept;
uint64_t level_size(uint64_t object_va, uint32_t face, uint32_t level) noexcept;
const uint8_t* level_data(uint64_t object_va, uint32_t face, uint32_t level) noexcept;
uint32_t dirty_generation(uint64_t object_va) noexcept;

}
```

`ResourceView` carries kind, format, usage, pool, fvf, width/height/depth,
levels, faces, block size, `size_bytes`, `dirty_generation`, `container`,
`device`, `data` (level 0 / face 0), and for shaders and declarations `code`,
`code_size`, `code_hash`, `shader_version`, `element_count`.

## Device slots that changed

23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 34, 35, 36, 37, 38, 39, 40, 86, 91,
106. Nothing else in the device vtable was touched: slot 18 `GetBackBuffer`
still returns the old shim surface, slots 33, 41, 42, 43, 59, 60, 61 and all
state slots keep their old handlers. The old `d3d9_dev_create_*` functions and
their helpers (`make_resource`, `make_buffer`, `full_mip_count`,
`trace_d3d9_create`) are deleted because nothing uses them now.

## Tests

`tools/d3d9_res_test/d3d9_res_test.cpp` fakes guest memory like
`tools/d3d9_state_test` and calls every vtable method **through the real
dispatch table**, so the vtable wiring is tested too. It covers: the format
table, mip chain pitches and sizes for linear and DXT formats, lock with and
without a rect, data written through `pBits` and read back through a second
lock, partial and out-of-range buffer locks, `UpdateSurface` and `StretchRect`
copies checked pixel by pixel, nearest-neighbour scaling, `ColorFill`,
`GetSurfaceLevel` aliasing plus the lifetime after the texture is released,
refcount sequences, shader bytecode copy and hash stability with the two-call
`GetFunction` pattern, vertex declaration copy, private data, render targets,
and two threads locking different buffers 400 times.

```
clang++ -std=c++20 -U__ANDROID__ -Ishims -Iruntime -Wall -Wextra -Werror -pthread \
  tools/d3d9_res_test/d3d9_res_test.cpp shims/d3d9_resources.cpp \
  -o build/d3d9_res_test && ./build/d3d9_res_test
```

Result: `209 passed, 0 failed`.

## TODO next

* A real renderer upload: `lookup()` + `level_data()` + `dirty_generation()` now
  give everything the DXVK path needs. Draw calls (81-85) are still stubs.
* `SetRenderTarget` stores one pointer per index 0..3, but nothing consumes it
  yet.
* `GetFrontBufferData` (33) is untouched.
* Palettes (71-74) and `GenerateMipSubLevels` (mip generation) are no-ops.
* `StretchRect` for formats other than equal linear formats logs once and does
  nothing.
* `GetDC`/`ReleaseDC` return null. No UI code uses them so far.

## Unsure items

* `D3D9Object` objects from `graphics_vulkan_shim.cpp` (the slot 18 back
  buffer) are not in this module's registry. If the game passes one to
  `StretchRect` or `UpdateSurface`, the call is `S_OK` and does nothing.
* A surface holds a reference on its texture. If the game releases the texture
  and expects the surface to die too, it does not; that is D3D9 behaviour, but
  it means the buffer lives until the last surface is released.
* `find()` returns a raw pointer after releasing the registry lock. A `Release`
  on another thread can delete the object between the lookup and the use. Real
  D3D9 has the same rule (do not release while another thread calls it), but
  this is the one place with a possible use-after-free.
* `QueryInterface` writes `this` back for every IID, without AddRef, like the
  old shim. A game that checks the IID gets a pointer that may not support the
  interface.
* Locking the same resource twice is allowed (the second lock overwrites the
  flag). Real D3D9 returns `D3DERR_INVALIDCALL`; failing here was the safer
  choice for a game that does not check the HRESULT.
* The create counters also count an object that failed during allocation and
  was destroyed at once.
* CI is the first real link of `liboutlast.so` with the new file. `shims/*.cpp`
  is auto-globbed, so no build file changed.
