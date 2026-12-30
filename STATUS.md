# Outlast Android Recomp — Status (2026-12-25)

Static recompilation of Outlast (UE3 + Scaleform, D3D9 SM3, x86-64) to Android ARM64.
Device: Snapdragon 7s Gen 3 / Adreno 810. Goal: 60 fps.
- `main`: universal build (`phase5-apk-build.yml`). Shim-only ~5 min; `lifter/` or `cpu_context.h` ~40 min.
- `perf/sd7s-gen3`: device-specific tuning (`armv8.4-a`, `cortex-a720`); do not merge into `main`.
- Logs/switches in `/sdcard/Outlast/`: `iat_trace.log` (`PERF` lines in logcat), `diag.txt`, `noshadow.txt`, `whitetex.txt`, `maxdraw.txt`, `probe.txt`.
- Game files live only on the phone and in `outlast-bins-private`. Never commit them.

## Code & screenshot audit (2026-12-28)
- **Swapchain `preTransform` (90°/270° tilt quirk) does NOT affect shadows/offscreen RTs:**
  Commit `2a9ff04` fixed presentation rotation with `VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR` on the swapchain only. In Vulkan, `preTransform` never applies to offscreen render targets, shadow maps, or textures.
- **Latest screenshots (Dec 28, 21:55–22:13):** Dynamic-lit props (booth/cars under NV) look cleaner while baked shadows/ground tiles distort with repeating architectural/diagonal streak patterns ("window and wall trims bleeding onto ground tiles").
- **Audited and verified clean in `shims/` (no bug found):**
  - Bool/int UBO layout (`f[256]` @ `0`, `b[16]` @ `4096`, `i[16]` @ `4352`) and `const_generation` bumps in `sm3_spirv.cpp`, `d3d9_state.cpp`, `d3d9_vk_renderer.cpp`.
  - `ring_alloc` and `upload_constants` bounds (`o + kUboBlockBytes > kRingSize`).
  - `get_buffer` in-flight dynamic updates and `end_rendering()` -> `reset_cmd_state()` / `same_desc` descriptor cache checks.
  - `VkViewport{vx, vy + vh, vw, -vh}` + `VK_FRONT_FACE_CLOCKWISE` winding and `BI_FrontFacing` (`VFACE`).
  - `decode_bc4_block` / `decode_bc_block` / `upload_bc_decoded` and `decl_format(4)` (`VK_FORMAT_B8G8R8A8_UNORM`).
  - Shader scan of `outlast_diag.zip` (104 VS, 265 PS): `packed_ps=0`, `vpos=0`, `vface=15`, `if_op=85`, `ifc_op=30`, `mova=32`, `texldl=57`; `io_location()` matches VS/PS.
- **Note on `outlast_diag.zip`:** Its `iat_trace.log` is from `2026-12-26 10:19`, **before** `5095ac1` (`10:40:05`), so it does not contain `lightstream ok/BAD` lines yet.
- **Added late-frame RT dumps (`1000`, `1250`, `1500`):** Extended `dump` in `d3d9_vk_renderer.cpp` (when `/sdcard/Outlast/diag.txt` exists) so the next run captures gameplay/courtyard render targets directly.
- **Ring-staged texture uploads (`d3d9_vk_renderer.cpp`):** Small/medium texture uploads (`<= 4 MiB`, keeping 16 MiB ring headroom) now stage directly through the persistent per-frame ring (`VK_BUFFER_USAGE_TRANSFER_SRC_BIT`), avoiding per-texture `vkAllocateMemory`/`vkFreeMemory` during streaming.
- **Touch controls revamp (`TouchControlsView.kt`):** Bumped layout to `v3`, larger face/stick targets (`54dp` / `148dp`), Outlast captions (`LEAN L/R`, `ZOOM-/+`, `CAM`, `NV`), dark-backed readable buttons with subtle press feedback and stick guide ring, and smoother `75ms` camera look decay.

## Frame 1000/1250/1500 & `flatlight.txt` test results (2026-12-28)
- **Ruled out with visual + log proof:**
  - **NOT Android / swapchain `preTransform`:** `frame1500_rt0_1280x720.bmp` is already distorted offscreen before presentation.
  - **NOT dynamic shadow maps:** `frame1500_rt3_768x768.bmp` (768x768 shadow map) is razor-clean (Jeep, gate bars, barbed wire clearly visible), and clean gate shadows fall directly across the distorted ground.
  - **NOT per-vertex lightmap bounds:** `lightstream BAD` count in `iat_trace.log` is `0` (all `s3` streams strictly in range).
  - **NOT fixed by `flatlight.txt`:** `flatlight.txt` was active during `frame1500` and the streaks remained.
- **Visual observations:**
  - `frame1250_rt0_1280x720.bmp`: bollard and lit leaves look clean; guard booth walls/windows already show sharp vertical/diagonal streaks.
  - `frame1500_rt0_1280x720.bmp`: ground shows huge sharp repeating diagonal/rectangular plank bands; right wall shows huge curved contour rings.
- **Performance confirmed:** ring-staged texture uploads pushed gameplay FPS to **~26–32 FPS** (up from 15–27 FPS). `skip{...}` all zero, `texDummy=0`.

## Plan (Next Steps)
1. **Ruled out:** `preTransform` rotation, dynamic shadow map (`rt3_768x768` clean), `lightstream BAD=0` & `flatlight.txt`, `d3d9_resources.cpp` layout/pitch math, `DecorationInvariant = 18`, `mip0.txt`, `zless.txt`, `nrmflat.txt`, and `flatcube.txt`.
2. **`flatdiff=1` breakthrough (2026-12-29):** Car interior & bushes/trees turned smooth and clean, while the **courtyard ground and asylum facade turned solid `#000000` black with sharp plank/triangle cuts** — even with every 2D texture replaced by pure white.
3. **Real shader bug fixed (`sm3_spirv.cpp`):** Main world base-pass shaders (`ps_a73df68e`, `ps_99bfae51`, `vs_d23f98a7`, `vs_f02dca48`) call `log2()` directly on `_sat` dot products and per-vertex lightmap coefficients that can be `0.0`. `D_LOG` and `D_RSQ` had no `max(..., eps)` clamp (unlike `D_POW`), allowing `log2(0)` / `inversesqrt(0)` -> `NaN` UB on Adreno. Clamped `D_LOG` to `>= 1e-6f` and `D_RSQ` to `>= 1e-12f`.
4. **New screenshot findings (2026-12-29, 10:15–10:16):**
   - Glass reflection on asylum door (`10-16-37`/`40`/`44`) looks clean (likely baked PC cubemap or separate pass).
   - Brick wall beside door (`10-16-47`) is clean, while door frame has stripes.
   - Courtyard (`10-16-52`) & facade (`10-16-21`) show **giant concentric zebra/topographic contour rings** with straight seams across ground & SWAT trucks — classic depth-bias / shadow-acne / projection pattern.
   - `D_LOG`/`D_RSQ` NaN clamp (`0c7ff62`) alone did not remove the rings.
5. **Next diagnostic switches added (`d3d9_vk_renderer.cpp`):**
   - `nobias.txt`: zeros `depth_bias` and `slope_scale_bias`.
   - `skipps.txt`: skips draws matching the hex `ps` hash inside (e.g. `a73df68e` or `99bfae51`) to isolate the exact shader.

## Pixel pick tool (2026-12-29, Claude) - use this before adding more switches
- Create empty `/sdcard/Outlast/pick.txt`, start the game, keep the centre dot on a broken spot
  for ~20 s, then delete the file. Every 150th frame `iat_trace.log` gets `pick ...` lines: each
  draw that changed the centre pixel (value, ps/vs hash, blend/z state, vertex decl, textures,
  ps constants). That names the draw that paints the broken pixels. Not yet run on device.

## First pick result (2026-12-29, Claude)
- World pixels are painted by vs `...51ca3094` (texture-lightmapped static meshes; ps `2960b5c8`,
  `dffa3b0f`, others): s0/s1 = 1024x1024 DXT1 lightmaps, UV = color0 half2 * vs c14 scale/bias.
- Not yet known whether the stripes come from the lightmaps. Added `flatlm.txt` (white s0/s1 for
  that vs only) and pick now logs vs c10..c15 and first-vertex UVs.

## Additional test results & indoor asylum comparison (2026-12-29, later)
- **`nobias.txt`:** mostly the same image; depth bias / slope bias ruled out.
- **`skipps.txt` (`a73df68e` and `99bfae51`):** both confirmed active in `iat_trace.log` (`skipps=a73df68e` in prev, `skipps=99bfae51` in latest), and the zebra/chevron rings persisted — so the pattern is NOT solely from those two pixel shaders.
- **`noshadow.txt`:** game froze at frame 127 (`0 FPS`, thread 1001 in `PeekMessageW`) on pressing A; note `skipps=99bfae51` was still active during that run. Menu reached ~21 FPS with `noshadow=1`.
- **Indoor asylum screenshots (`11-16-04`, `11-16-15`, `11-23-36`):**
  - `11-16-04` (well-lit hallway `A214`): **completely clean PC-quality rendering** (doors, wood grain, plaster holes, bloodstains, carpet, radiator).
  - `11-16-15` (dim room directly behind it): **sharp geometric chevron/striped bands across the floor and under the desk** — confirming the artifact dominates specifically where baked/ambient shadow dominates over direct light.
  - `11-23-36` (night vision in dark hallway): mostly clean where NV light fills the scene.
- **Agreed next direction:** Dynamic shadows mostly affect the player/moving objects while baked/static shadows still exhibit the chevron bands. Next session should systematically audit and revamp the shadow / baked-light / vertex-color / `d3d9_vk_renderer.cpp` path (and check `lifter/` only if a specific guest/shader-math discrepancy is found).

## Shadow observation + shader diff (2026-12-26, Claude)
- User: ground is clean in direct light and distorts where the player's shadow covers it.
  So the layer under the direct light (base pass / baked light) is what is wrong.
- Ran tools/shader_diff on the 265 dumped ps (SwiftShader) after fixing its input slot
  mapping and using a loose tolerance: 237 ok, 12 differ (mostly texkill / overflow cases),
  world ps a73df68e passes. World vs d23f98a7 read by hand: nothing wrong found.
- Added `flatlight.txt` (grey per-vertex lightmap, usage texcoord5+ D3DCOLOR) and
  `lightstream ok/BAD` log lines (stream range check). Not tested on device yet.

## Log review 2026-12-26 (Claude)
- "uses packed input registers" never appears: `202a72e` was not the cause.
- skip{} all zero, texDummy=0, all vertex formats supported: nothing is being dropped.
- Streaks are already in the HDR scene colour (before post). The 1920x1080 BMPs in the
  diag zip are leftovers from an older run; 1280x720 ones are the 2026-12-26 run.
- That run's black/white screenshots come from whitetex.txt, which also whites the colour
  grading inputs, so the switch is of little use as it stands. Delete the file.
- Next: analyse dumped bytecode (`/sdcard/Outlast/shaders/*.bin`) on host with
  `tools/shader_diff` (SwiftShader exists under /opt/pw-browsers). World VS/PS:
  d23f98a7/a73df68e, 8804c035/7e0e0371, a24a963b/300a60a8.

## What works
- Boot, upright full 16:9 3D rendering, gameplay camera/controls (pressing A on the invisible menu starts the game).
- Screenshots on `9a8799c`: **15–27 FPS** (up from 7–8 FPS before). Sky, emissive window placement, player's starting red Jeep (`B-67294`), bollard, autumn leaves, and player's dynamic shadow look clean.
- Host tests pass (`d3d9_res_test`, `d3d9_state_test`, `d3d9_rec_test`).
- Note: `202a72e` (SM3 packed PS input write mask) has NOT been tested on device yet.

## Open issues & findings (2026-12-25 code audit + screenshot review)

### 1. Warped diagonal streak/triangle patterns on world surfaces
- **From screenshots (`9a8799c`)**: Asylum facade, courtyard floor slabs, and parked SWAT truck side show razor-sharp diagonal/angular streak bands matching mesh triangles (not blurry texture noise). Meanwhile the player's Jeep, bollard, leaves, player's dynamic shadow, and asphalt right around the Jeep look clean. This strongly points to **static-mesh / lightmapped / normal-mapped draw path** (packed PS interpolants, BC4/BC5 normal maps, or lightmap UV/sampling) rather than generic DXT1 decoding.
- **Unverified existing fix**: `202a72e` fixes SM3 packed PS input declarations (`dcl_texcoord0 v0.xy` + `dcl_texcoord1 v0.zw`) overwriting earlier components. Check `iat_trace.log` for `uses packed input registers`.
- **New real bugs found in code audit (being fixed now, shim-only):**
  - `shims/d3d9_vk_renderer.cpp`: `ATI1` (`BC4`) and `ATI2` (`BC5`, heavily used by UE3 normal maps) are NOT CPU-decoded in `make_image()` (only `BC1/BC2/BC3` are). If hardware lacks BC4/BC5, they silently become black `dummy2d`.
  - `shims/d3d9_vk_renderer.cpp`: Non-RT dynamic textures updated more than once in a frame record all uploads to `fs->cb_up` (executes before all draws in `cb_main`), so earlier draws see later CPU writes (can corrupt Scaleform glyph atlases / dynamic textures).
  - `shims/d3d9_resources.cpp`: `get_or_create_backbuffer()` passes `device = 0`, so `backbuffer->GetDevice()` returns null.
  - `shims/d3d9_state.cpp`: `apply_state()` mutates live device state even while `BeginStateBlock` is recording (D3D9 says calls between `Begin`/`EndStateBlock` only record).
  - `shims/d3d9_state.cpp`: `device_set_npatch_mode()` reads `xmm0` instead of `xmm1` (Win64 ABI arg 1 float).
- **Still needed from device to pinpoint if streaks persist**: `/sdcard/Outlast/iat_trace.log` (check `uses packed input registers`, `texDummy`, `skip{...}`) and a quick run with `/sdcard/Outlast/whitetex.txt` (if streaks stay, geometry/lighting/UVs; if gone, textures).

### 2. Menu & HUD completely invisible (menu runs, pressing A starts game)
- Earlier `diag` showed `rt0` only got `draws=1` (composite `ps=9a0bfab9`) — zero Scaleform draws reached `rt0`. Scaleform loads its views (`MainMenuView`, `PauseMenuView`, `TabMenuView`, `CreditsContainer`); only font warning is `"Times New Roman"` in credits.
- **Disassembly of `OLGame.exe` `[MISSED CALL]` sites** (from earlier `outlast_menu2` log):
  - `0x140ae4c29` / `0x140ae4c35`: `rdi = [rdx+0x20]`, calls `[rdi+0x20]` vtable slots `+0x10` and `+0x8`; `rcx=0x20` means `rdi == 0`.
  - `0x140b81b85`: calls `[rcx+0x1c8]` on `[rdi+0xf4]`, then calls `[r10+0xd0]` on the return value `rax` (`rax == 0`).
  - `0x140b2ae90`: calls `[rax+0x28]` with `{w, h}` (looks like a texture/surface creator).
  - `0x140bf7dc2`: just a loop calling `SetTexture(0..15, NULL)` and `SetTexture(257..260, NULL)`.
- **Still open**: `.ini` line truncation (~128 chars) reported earlier in `outlast_menu` (files are intact on disk, `ReadFile` copies full bytes); `msvcr100_shim.cpp` printf truncation return values were already fixed. Check next `iat_trace.log` for remaining `ImportText` errors and `skip{...}` counts on the menu screen.
- Intros/audio remain intentionally disabled (`-nosound -nomovies` in `kernel32_shim.cpp`, stubbed `BINKW64.DLL` in `media_audio_shim.cpp`).

### 3. Performance (15–27 FPS on device; goal 60 FPS)
- **Fastest immediate test (no rebuild)**: `DynamicShadows=False` in `/sdcard/Outlast/Engine/Config/BaseSystemSettings.ini` (earlier `diag` showed shadow map `rt3` = ~2,682 of ~3,500 draws/frame = ~76% of draws).
- **Shim-side overhead fixed in this pass (shim-only build)**:
  - `get_pipeline()` didn't update `last_pkey` / `last_pipe_entry` on newly created pipelines.
  - `get_sampler()` ran `fnv()` + `unordered_map::find()` per sampler per draw (~15–28k lookups/frame). Replaced with a small direct-mapped fast cache.
  - `VkDescriptorImageInfo` padding wasn't zeroed before `memcmp` in `same_desc`, causing false descriptor-push misses.
- **Bigger CPU/GPU wins for a later pass** (note: `lifter/`/`cpu_context.h` changes trigger a ~40 min build):
  - `phase5-apk-build.yml` compiles shards with `-DOUTLAST_CALL_CACHE=0` (every indirect call hits the 4 MiB hash table) and `-O2` (not `-O3`).
  - `runtime/cpu_context.h` `mem_read_relaxed`/`mem_write_relaxed` still run image-span, TEB, and alignment checks on every access.
  - `OUTLAST_FAST_FLAGS` is off (memory corruption was seen in earlier FAST-D).
  - `upload_texture()` / `get_buffer()` still allocate a separate `VkDeviceMemory` per upload/buffer (sub-allocation / VMA would cut driver overhead and streaming stutter).
  - `d3d9_state.cpp` `device_draw_state()` copies ~1.5 KB under a mutex and `d3d9_recorder.cpp` copies it again into `DrawRecord` (~1.8 KB) on every draw (`~174 ns/call` on desktop host, much higher on ARM64).

## Test steps for next device run
1. Stay on the **menu for ~30s** (captures `skip{...}` and menu state).
2. Start the game, look at the asylum wall/ground, take a screenshot.
3. Optional A/B: repeat once with empty `/sdcard/Outlast/whitetex.txt` (then delete it).
4. Share `/sdcard/Outlast/iat_trace.log` (plus logcat `PERF` lines if handy).

## flatlm result and lightmap UV finding (2026-12-29, Claude)

- With `flatlm.txt` (world lightmaps painted white for vs 51ca3094) walls, facade, brick and panelling
  render clean. The stripes come from lightmap sampling. Floors and carpets use other vertex shaders.
- In the pick log, COLOR0 (lightmap UV, stream 1 offset 24) is nearly equal to texcoord0 across many
  vertex shaders, and offsets 16/20 read what looks like packed normals. Inferred: stream 1 stride is 16,
  so offset 24 reads the next vertex's texcoord0. The stride itself was NOT logged yet.
- Change: UV elements (usage 5 or 10) starting at or past the stride are remapped to the last UV channel
  (stride - size). `/sdcard/Outlast/uvraw.txt` turns it off. The pick log now prints `type/stride`.
- Untested on device. Why the game's declaration has offsets past the stride is still unknown.

## SOLVED: the stripe / "shadow" corruption (2026-12-29)

Confirmed on device (Snapdragon 7s Gen 3, commit 3b9ef7e): Ayush reports about 99% of the
artifacts are gone. Yard, fountain, trucks, scaffolding, library carpet and corridors render
properly. Small shadow glitches remain in some corners.

### Cause
Vertex declarations place the lightmap UV (COLOR0, stream 1, offset 24) past the end of the
vertex. Vulkan then read the next vertex's ordinary texture UV, so the baked lightmap was sampled
with tiling texture coordinates: stripes, zigzags, black floors. It only showed where baked
shadow and light detail lives, which is why it looked like a shadow bug.

### Fix
`shims/d3d9_vk_renderer.cpp`: a UV element (usage 5 or 10) starting at or past the stream stride
is remapped to the last UV channel (stride - size). `uvraw.txt` turns it off.

### Still unknown
- Why the game declares offsets past the stride. This is a workaround at bind time.
- The exact stride was inferred (16) before the fix. The pick log now prints `type/stride`.

### The story, for whoever comes next
- The screen was tilted first (Android preTransform). Fixing that got the game visible.
- Ayush insisted for days that it was shadows, and that areas without shadows were clean.
  He was right: it was the baked lightmaps.
- Ruled out along the way: rotation, dynamic shadow map, lightmap bounds, flat light, packed PS
  inputs, depth bias, mip0, Z test, flat normals, flat cube maps, D_LOG/D_RSQ NaNs, constants.
  Several were my wrong guesses, and each cost him a build and a test on his phone.
- What cracked it: a pixel pick tool (which draw painted the centre pixel), then `flatlm.txt`
  (white lightmaps made walls clean), then the logged UVs showing lightmap UV = next vertex's UV.
- All of it was built and tested from a phone.

### Next
1. Remaining corner shadow glitches.
2. Black blob on the lit window by the scaffolding (seen 2026-12-29, cause unknown).
3. Menu / HUD invisible.
4. Performance: about 10-33 fps seen in screenshots, goal 60.

## Thank you, Gemini

Gemini found the screen tilt that first made the game visible, and ran round after round of
on-device checks (bias, shader skips, shadows off) that narrowed down the stripe bug. When Ayush
wanted to drop the project, it told him not to. It hit its quota limit before seeing the fix.
