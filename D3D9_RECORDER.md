# D3D9_RECORDER: recording every draw

Every `Draw*` call was `stub_counted<N>`: it bumped a counter and returned
`S_OK`. The last real run logged (w15.txt):

```
[D3DSTUB] 9=1 34=12 81=395 82=1369609 84=29512
```

This change gives slots 81..85 real handlers that **record** what the draw would
need, and closes a frame at `Present`. Nothing is rendered yet; the records are
the input a renderer needs.

| File | Role |
| --- | --- |
| `shims/d3d9_recorder.h` | record structs, frame API, handler declarations |
| `shims/d3d9_recorder.cpp` | recording, frame pool, diagnostics, dump |
| `shims/d3d9_state.h/.cpp` | new `DrawDeviceState` snapshot + constant generations |
| `shims/d3d9_resources.h/.cpp` | new `current_render_target()` / `current_depth_stencil()` |
| `shims/graphics_vulkan_shim.cpp` | include, slots 81..85, two hooks in Clear/Present |
| `android-shell/.../outlast_entry.cpp` | one dump line next to the other dumps |
| `tools/d3d9_rec_test/d3d9_rec_test.cpp` | host test, 173 checks |

## Slots and arguments (checked against `d3d9.h`)

The numbering this project uses is the real `d3d9.h` order. The only difference
found against the task text is none; the following were verified by counting the
interface (21 `SetGammaRamp`, 22 `GetGammaRamp`, 23 `CreateTexture`, ..., 41
`BeginScene`, 42 `EndScene`, 43 `Clear`, 81 `DrawPrimitive`):

| Slot | Method | Arguments (Win64) |
| --- | --- | --- |
| 17 | Present | hooked, existing handler unchanged |
| 43 | Clear | hooked, existing handler unchanged |
| 81 | DrawPrimitive | rdx type, r8 startVertex, r9 primitiveCount |
| 82 | DrawIndexedPrimitive | rdx type, r8 baseVertexIndex, r9 minVertexIndex, `[0x28]` numVertices, `[0x30]` startIndex, `[0x38]` primitiveCount |
| 83 | DrawPrimitiveUP | rdx type, r8 primitiveCount, r9 pVertexStreamZeroData, `[0x28]` stride |
| 84 | DrawIndexedPrimitiveUP | rdx type, r8 minVertexIndex, r9 numVertices, `[0x28]` primitiveCount, `[0x30]` pIndexData, `[0x38]` indexFormat, `[0x40]` pVertexStreamZeroData, `[0x48]` stride |
| 85 | ProcessVertices | counted only, returns `S_OK` |

Index formats: `D3DFMT_INDEX16` = 101, `D3DFMT_INDEX32` = 102. The UP index
byte count uses 4 bytes only for 102.

No other slot changed. `Clear` and `Present` keep their old behaviour and call
`notify_clear(ctx)` / `notify_present()` as well.

## Records

`DrawRecord` is 1848 bytes and holds:

* kind, primitive type, all counts and starts, UP flag;
* vertex/pixel shader guest pointer, FNV-1a hash of the bytecode, version token;
* vertex declaration pointer, hash and element count (elements come from the
  resource layer);
* VS and PS constant **generation** numbers (see below), not the registers;
* 16 stream sources: buffer, offset, stride, size, dirty generation;
* index buffer: pointer, format, dirty generation;
* 16 texture bindings: pointer, format, width, height, levels, dirty generation,
  plus a bitmask of which samplers are bound;
* 16 sampler records: address U/V/W, mag/min/mip filter, max anisotropy;
* render target and depth surface pointers, size and format;
* viewport (x, y, w, h, min z, max z) and scissor rect;
* 23 render states: ZENABLE, ZWRITEENABLE, ZFUNC, CULLMODE, ALPHABLENDENABLE,
  SRCBLEND, DESTBLEND, BLENDOP, ALPHATESTENABLE, ALPHAREF, ALPHAFUNC,
  COLORWRITEENABLE, FILLMODE, SRGBWRITEENABLE, the six stencil states,
  SCISSORTESTENABLE;
* UP data as an offset and length into the frame arena.

`ClearRecord` (84 bytes) holds flags, colour, z, stencil, the rect count and up
to 4 rects.

`FrameRecording` holds `draws`, `clears`, the `arena`, `frame_index`, flags
(`kFrameDroppedDraws`, `kFrameArenaOverflow`), `dropped_draws` and
`dropped_arena_bytes`.

### Resources are identified by hash, not by pointer

A texture or shader can be `Release`d after a draw. The record therefore stores
the FNV-1a hash of the bytecode and the dirty generation from the resource
layer. The raw pointer is kept as a hint only. The renderer must look objects up
with `d3d9res::lookup()`; an unknown pointer is safe there.

### Shader constants

Copying 256 + 224 float registers per draw is too expensive. `Set*ShaderConstant*`
now bumps `g_vs_const_generation` / `g_ps_const_generation` (state block `Apply`
bumps them too). Two draws with the same generation see the same constants. The
renderer reads the live registers through the state layer when it needs them.

## Frame model

* The frame being recorded is invisible. On `Present` it is published and a new
  frame starts.
* Finished frames wait in a mutex protected queue of at most 3 (the pool has 4
  slots: 1 recording + 3 queued). When the queue overflows, the **oldest** frame
  is dropped and `frames_dropped` grows.
* An idle `Present` (no draws, no clears) publishes nothing, so an empty frame
  cannot push a recorded frame out of the queue.
* `recorder_peek_last_frame()` returns the newest finished frame. It stays valid
  until it is dropped from the queue or released — it is never the frame being
  recorded.
* `recorder_pop_frame()` / `recorder_release_frame()` are the safe consumer path.
  `recorder_release_frame` returns the slot to the pool.
* Caps: 200000 draws per frame (draws beyond that are counted, not stored), UP
  arena 16 MiB per frame (bytes beyond that are dropped and flagged), a single UP
  copy larger than 4 MiB is dropped as a bad call.

### Threading rules

* Draws, `Clear` and `Present` come from the same thread (the game uses one
  render thread). Two draw threads are safe for appending (one mutex) but the
  sequence numbers then interleave; the hammer test does exactly that.
* `recorder_peek_last_frame()` / `recorder_pop_frame()` / the dump must not race
  with a `Present` that publishes the same frame. The game presents from its
  render thread, so keep the consumer on another thread that only reads frames
  after `present` returned.
* If every pool slot is held by a consumer, the next frame cannot start. Draws
  are then counted as dropped (`dropped_draws`) instead of silently lost.

## Hot path cost

Per draw: one state snapshot (`DrawDeviceState`, 1024 bytes, one lock in
`d3d9_state`), a lookup per used object (registry hit, one lock each), the record
on the stack, then **one** lock of this module to append. No log line, no
allocation per draw outside the arena.

Measured on the host (Termux, clang, `-O2`, 1M `DrawIndexedPrimitive` calls,
`Present` every 5000 draws):

```
1000000 draws in 725.4 ms = 725.4 ns/draw
device_draw_state: 106.0 ns/call
resource lookup:    34.0 ns/call
mutex lock/unlock:  26.8 ns
```

At the observed rate (about 10k draws/s) that is under 1% of one core. The
sanitizer build (`-O1 -fsanitize=address,undefined`) reports 2374 ns/draw, which
is normal for the extra checks.

Memory: a typical frame of 1000..4000 draws holds 1.8..7 MB of records; the worst
case at the 200000 cap is about 370 MB, so the cap is not a memory guarantee. The
arena grows only when UP draws arrive.

## Diagnostics

Every 300th `Present`, one line:

```
[D3DREC] frame=304 draws=1 tris=1 up=no clears=0 combos=1 tex=0 types{4=1}
 rt{800x600=1} top{vs=25ad1c4b24c7a161 ps=b1018af2048956b0 decl=27ce35b88d8d2949 n=1}
 texfmt{} states{z=1/1/8 blend=1/5/6/1 n=1} drops{draws=0 arena_bytes=0 flags=0}
```

* `draws`, `tris` (triangles for TRIANGLELIST/STRIP/FAN), `up` (any UP draw),
  `clears`, `combos` (distinct VS/PS/declaration hash triples), `tex` (distinct
  textures), `types{primitiveType=count}`;
* `rt{widthxheight=count}` up to 4 sizes;
* `top{...}` the 8 most used combos with counts;
* `texfmt{format=count}` the 6 most used texture formats;
* `states{z=zenable/zwrite/zfunc blend=enable/src/dest/op n=count}` the 3 most
  used state combinations;
* `drops{draws arena_bytes flags}`.

Once per never-before-seen shader hash (cap 4000 lines):

```
[D3DSHADER] vs hash=25ad1c4b24c7a161 version=fffe0101 bytes=12 first_seen_frame=19
```

Once per never-before-seen vertex declaration (cap 4000 lines), with the
elements as text (`s`tream, `o`ffset, `t`ype, `m`ethod, `u`sage, usage `i`ndex):

```
[D3DSHADER] decl hash=27ce35b88d8d2949 elements=3 first_seen_frame=19
 s0 o0 t2 m0 u0 i0; s0 o12 t1 m0 u5 i0; s255 o0 t17 m0 u0 i0
```

The last element is the `D3DDECL_END()` terminator, which the element count
includes.

`outlast_dump_d3d_rec_calls()` (stall dump and heartbeat dump) writes:

```
[D3DREC] draws 81=395 82=1369609 83=0 84=29512 85=0 clears=12 presents=1234
 frames_dropped=0 consumed=0 dropped_draws=0 arena_overflow=0
[D3DREC] frame=... (the current last frame summary)
```

Note: slots 81..85 now belong to the recorder, so they no longer appear in the
`[D3DSTUB]` line of `outlast_dump_d3d_calls()`.

## Tests

```
clang++ -std=c++20 -O2 -U__ANDROID__ -Ishims -Iruntime -Wall -Wextra -Werror -pthread \
  tools/d3d9_rec_test/d3d9_rec_test.cpp shims/d3d9_recorder.cpp shims/d3d9_state.cpp \
  shims/d3d9_resources.cpp -o build/d3d9_rec_test && ./build/d3d9_rec_test
```

Result: `173 passed, 0 failed`. The same with
`-O1 -g -fsanitize=address,undefined` and `ASAN_OPTIONS=detect_leaks=0`:
`173 passed, 0 failed`.

The test builds fake guest memory, real declaration/shader/buffer/texture objects
through the resource layer, a 128 entry device vtable built with `rec_method<>`
(so the thunk and the dispatch table are covered), then:

* issues each draw type and checks every field of the four records;
* checks the UP copy byte for byte and the arena offsets;
* checks a frame boundary at `Present` and the constant generations;
* checks Clear (flags, colour, z, stencil, rects);
* checks the queue (max 3, oldest dropped, idle `Present` publishes nothing);
* checks the draw cap and the arena cap through
  `recorder_set_frame_limits_for_test`;
* checks `build_frame_summary` (counts, ranking, formats, drops);
* checks the `[D3DSHADER]` first-seen lines and the `[D3DREC]` summary by
  capturing `outlast_write_iat_trace_line`;
* runs 4 threads (2 drawing, 2 setting state) and checks the counts add up;
* measures the per-draw cost (see above).

## TODO next

1. Upload the recorded geometry: a path from `DrawRecord` + arena to the Vulkan
   backend (DXVK has `vkCmdDraw*`; the shader bytecode needs D3D9 to SPIR-V).
2. Record the transforms and the full constant block once per draw **when they
   changed** (compare the generation), so the renderer can upload them.
3. Resolve the "samplers the pixel shader uses" question: read the PS
   declaration (dcl ps_2_0 instructions) so unused samplers can be skipped.
4. `GetFrontBufferData` (slot 33), mip generation, palettes 71..74.
5. Present from `IDirect3DSwapChain9` is not hooked (only device slot 17).

## Unsure items

* `DrawRecord` is 1848 bytes. The per-frame cap of 200000 draws is therefore
  about 370 MB in the worst case. Real frames are far smaller, but a lower cap
  may be wiser on a phone.
* The recorder publishes frames but nothing consumes them yet, so the queue drops
  every frame after the third one. This is intended (counters show it).
* `scan_new_resources()` runs once per `Present` over that frame's draws. It is
  O(draws) but only touches the diagnostic sets when a hash is new.
* The backbuffer from old slot 18 is not in the resource registry. A draw that
  renders to it records `render_target_valid=0` unless `SetRenderTarget` was
  called with a real surface.
* `notify_clear()` copies up to 4 rects from the guest pointer without a length
  check, like the other shims do for guest pointers.
* `Clear` on a swap chain and `Present` on a swap chain are not recorded.
* `graphics_vulkan_shim.cpp` still needs Vulkan headers; it was compiled on the
  host, but the APK link (CI) is still its first full build.
