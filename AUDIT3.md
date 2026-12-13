# AUDIT3: why tid 1022 never finishes a frame

Read-only audit. Branch `audit3`, base `origin/main` = 2f6767f. No source file is changed.

Question: which loop in 0x14080af40 (and its callers 0x14082c810, 0x1409073c0) walks a list or a tree,
and why would it never end?

Short answer: **0x14080af40 has no list or tree walk.** It has three count-bounded loops. All three can only
spin if the count in its own object is absurd. The list-like walks in this call path are in *other*
functions: the sparse-set iterator loop in 0x1409073c0 and the per-4-vertex loop in 0x140235ab0
(both reached from 0x14080af40). None of their bounds is written by a shim.

---

## 0. How the code was read, and one trap

`llvm-objdump -d --x86-asm-syntax=intel --start-address=... --stop-address=... binaries/OLGame.exe`.

**Trap: `.pdata` is chunked here.** Many hot functions are split into 3+ `.pdata` entries
(UNW_FLAG_CHAININFO pieces). Example: 0x1409073c0 looks like a 13-byte function in `.pdata`
(`0x1409073c0..0x1409073cd`) but the real function is **0x35e bytes** (`0x1409073c0..0x14090771e`
in the symbol list, split at 0x1409073cd and 0x140907498). Function sizes below come from
`build/olgame_symbols.json`, not from `.pdata`. Any future work that reads loop bounds from `.pdata`
will cut functions in half.

Sizes used (symbol list):

| VA | size | role found in this audit |
|---|---|---|
| 0x14080af40 | 0x5ce | Scaleform/GFx renderer: submit vertex/index batches to the RHI |
| 0x14082c810 | 0x1a9 | draw one indexed vertex range (calls 0x14080c6e0, then device +0x3f0 with `[rbx+0x1fc]/[rbx+0x1fe]`) |
| 0x1409073c0 | 0x35e | scan a 24-byte-entry table with an iterator, keep the nearest hit |
| 0x1408d7b70 | 0x19e | draw one transformed run, scale `1.0/[obj+0x160]` (text-style) |
| 0x140bf62a0 | 0x8c | unbind stream sources 0..[obj+0x1a4] (device +0x320/+0x330) |
| 0x140c03370 | 0xb9 | bind texture + shader (device +0x2b8 SetVertexDeclaration, +0x2e0 SetVertexShader) |
| 0x14013f990 | 0x220 | no loop at all |
| 0x140bf6a40 | 0xdd | create a resource object and register it with the RHI (`call [rhi+0x640]`) |
| 0x140235ab0 | 0x768 | fill a vertex colour/normal array from a mesh, 4 vertices per pass |

---

## 1. (a) The loops in 0x14080af40 and their exit conditions

0x14080af40 has exactly **three** backward branches (all others are forward):

```
14080b0f8:  cmp ebp, dword ptr [rbx + 0x70]      ; batch count A
14080b0fb:  jl  0x14080b000                      ; loop A: rdi/ebp = 0 .. countA-1

14080b204:  cmp ebp, dword ptr [rbx + 0x80]      ; batch count B
14080b20a:  jl  0x14080b117                      ; loop B: index 0 .. countB-1

14080b39d:  cmp ebp, dword ptr [rbx + 0x90]      ; batch count C
14080b3a3:  jl  0x14080b240                      ; loop C: index 0 .. countC-1
```

Each loop is a plain `for (i = 0; i < count; ++i)`: `ebp` is the counter, it is incremented by `inc ebp`
(0x14080b0f3 / 0x14080b1ff / 0x14080b398) and compared to a dword in the renderer object `rbx`.
There is no sentinel, no `next` pointer and no "until empty" test. So these three loops are
**not** the never-ending structure: they end after `count` passes unless `count` is ~2^31
or the array keeps growing under the loop (see H3).

After the loops come three fixed draws, not loops: 0x14080b3ce (count `[rbx+0x10]`, clamped to 0x40),
0x14080b414 (`[rbx+0x16]`, clamped to 0x40), 0x14080b460 (`[rbx+0x28]`, clamped to 0x10). Each is
guarded by `test edx,edx; jle` so a zero or negative count skips it.

## 2. The loops in the functions that were sampled

Real loop exits, taken from the symbol-sized ranges:

**0x140235ab0** (called twice at the head of 0x14080af40: 0x14080afd3 and 0x14080afe5)

```
140235baa:  mov eax, dword ptr [rdi + 0x18]     ; element count (vertices)
140235bad:  cmp ebx, eax
140235baf:  jl  0x140235bd9                     ; bounds check, skips the assert below
...
140235d6a:  mov eax, dword ptr [rdi + 0x18]
140235d6d:  sub eax, 0x4
140235d70:  cmp ebx, eax
140235d72:  jl  0x140235ba6                     ; loop: ebx += 4, r13 += 4
```

This is the "walk an array" loop you are looking for, but it is an **array**, not a list:
it processes 4 vertices per pass (`add ebx,4` at 0x140235d5e, `add r13,4` at 0x140235d61), reads
`[rdi+0x10]` (pointer to 4 source objects), calls `[[rdi+0x10]+8*k]->vt[0x18]` for each of the four
(one virtual per vertex, 0x140235bec/0x140235c40/0x140235c8f/0x140235ce3), packs the four floats and
stores one `movdqa` per pass at `[[rsi+4] + 16*(ebx/4)]` (0x140235d65).
Two more loops in the same function: 0x1402360ae (`cmp ebx,eax`, same shape) and
0x1402361f3 (`cmp r12d,[rdi+0x28]`, a second dimension). All are count-bounded.

**0x1409073c0** (the one that really looks like a container walk)

```
1409075c6:  mov rax, [rsp + 0x30]               ; iterator/holder
1409075cb:  mov ecx, [rsp + 0x3c]               ; current key / bit mask
1409075cf:  cmp ecx, dword ptr [rax + 0x18]     ; against a count
1409075d2:  jl  0x140907520                     ; loop
```
Inside the body: a 24-byte stride table lookup (`lea rdx,[rax+2*rax]` = 3*idx, then
`[rcx + 8*rdx]` / `[rcx + 8*rdx + 8]`, 0x14090752f..0x140907533), three reject tests
(null, `[+0x10]==0`, `[+0x44] != esi`), a squared-distance test against a radius
(`[r8+0x90/0x8c/0x94]` minus `[rbx+0x54/0x58/0x5c]`, compared with
`[rbx+0x6c]^2 + [r8+0xa4]^2`, 0x14090754d..0x1409075b0) and a "keep the nearest" store to
`[rbx+0x10c]` (0x1409075b5). The current key is then advanced by a **guest call**:

```
1409075c1:  call 0x140588fc0                    ; sparse-set / bitmask iterator
```

0x140588fc0 is the standard "next set bit" iterator: it masks `[r9+0xc]` and `[r9+0x18]`, indexes a
32-bit word array `[[[r9+0x10]+0x10] + 4*(idx)]` (0x140589008), and stores the next key back into
`[r9+0x1c]` / the walk position into `[r9+8]`. **The loop condition compares a value that this call
writes.** If that call ever fails to advance (empty mask, count 0, corrupt word array), the caller
spins forever on the same key: compare and jump, no I/O, no shim call.

**0x140bf62a0** (called from 0x140c03370 at 0x140c0338f)

```
140bf62ee:  inc edi
140bf62f0:  cmp edi, dword ptr [rbx + 0x1a4]    ; highest stream index + 1
140bf62f6:  jle 0x140bf62c0                     ; loop over stream sources
```
Each pass calls device `+0x320` (SetStreamSource) and `+0x330` (SetStreamSourceFreq)
(0x140bf62d3, 0x140bf62e8), then clears `[rbx+0x1a4] = -1` after the loop (0x140bf62f8).
Bounded by a dword the draw code itself sets. If that dword is left at a huge value the loop is
effectively infinite, but it would be calling the device virtual every pass (see §4).

0x14082c810, 0x140c03370, 0x14013f990, 0x140bf6a40, 0x1408d7b70 have **no** backward branch.

## 3. (b) What data each loop reads

| Loop | Bound / data | Where it comes from |
|---|---|---|
| 0x14080af40 loops A/B/C (0x14080b0f8, 0x14080b204, 0x14080b39d) | `[rbx+0x70]`, `[rbx+0x80]`, `[rbx+0x90]` counts; arrays at `[rbx+0x68]`, `[rbx+0x78]`, `[rbx+0x88]`, 12-byte records {int32 index, uint16 minIndex, uint16 numVerts, uint16 count} | the renderer's own batch arrays, filled by GFx command processing. Not a shim. |
| 0x140235ab0 (0x140235d70) | `[rdi+0x18]` vertex count, source `[rdi+0x10]`, dest `[rsi+4]` | the mesh being drawn |
| 0x1409073c0 (0x1409075cf) | `[holder+0x18]` count, 24-byte entries, plus the key written by 0x140588fc0 | renderer container (see §2) |
| 0x140bf62a0 (0x140bf62f0) | `[rbx+0x1a4]` stream count | set by the draw code, cleared to -1 after the loop |

Note also the per-batch range checks in 0x14080af40: `cmp esi,[r14+0xc]` / `cmp esi,[r15+0x18]`
(0x14080b051, 0x14080b15b, 0x14080b287) jump to an assert helper `0x1400a9650` when the index is out of
range. 0x1400a9650 is the UE3-style "format a message and report" routine (it allocates a 0x2390-byte
frame, 0x1400a965b-0x1400a9665, and pulls in GFx::System). It returns; it does not abort. So a corrupt
index produces log spam, not a hang.

## 4. (c) Does the bound come from our shims or stubs?

**No, not for any of the loops above.** The counts are read from game objects. But three shim facts
matter for the *content* of those loops:

1. **Every D3D9 getter is `stub_s_ok`.** `shims/graphics_vulkan_shim.cpp:1107-1135` fills the device
   vtable with `stub_s_ok` and then replaces only ~30 slots (Create/Present/Set*/Begin/End/Clear...).
   `GetTransform`, `GetRenderState`, `GetStreamSource`, `GetIndices`, `GetVertexShader`,
   `GetPixelShader`, `GetTexture`, `GetRenderTarget`, `GetViewport`, `GetFVF` are **all** the generic
   stub: they return `S_OK` (0) and **write nothing** to the out-param. Any guest code that does
   `if (SUCCEEDED(GetX(&v)) && v == expected)` therefore reads an uninitialised stack slot.
   In the sampled functions this is one level away: the calls at 0x14080b0e3/0x14080b1ef (+0x410),
   0x14080b387 (+0x318), 0x14082c990 (+0x3f0) go to the game's **own** RHI object
   (`[[0x141ffb0b0]]`, vtable 0x141a11420, a guest vtable: +0x318 = 0x140bed320,
   +0x3f0 = +0x410 = 0x140bdb8d0). Those wrappers are guest code. 0x140bdb8d0 only calls
   `memcpy` (0x140bdb946 -> IAT 0x1414609a0 = MSVCR100!memcpy) and sets a dirty flag
   (`[rdi+0x44] = 1`, 0x140bdb93f). So the D3D9 getters are *not* read by these loops.

2. **Time is real.** `QueryPerformanceCounter` (kernel32_shim.cpp:972) returns CLOCK_MONOTONIC ns,
   `GetTickCount` (:990) returns monotonic ms, `timeGetTime` (win32_misc_shim.cpp:112) too.
   No time-based timeout in this code can be starved by a frozen clock.

3. **The IAT counter is the key evidence.** During the 15 s stall `total_iat_calls` was constant.
   Every one of these loops that reaches the RHI ends in `memcpy` (an IAT call) per batch. So a spin
   inside 0x14080af40's loop A/B/C, or inside 0x140bf62a0's stream loop (device virtual per pass),
   would *raise* the IAT count. A spin that makes no IAT call can only be:
   - 0x1409073c0's iterator loop (body calls only 0x140588fc0, a pure guest function), or
   - 0x140235ab0's vertex loop if the virtual `[[rdi+0x10]+8k]->vt[0x18]` is a trivial guest getter
     (the four calls per pass are guest code; no IAT unless one of them reaches a shim), or
   - the main thread's wait loop *if* the FEvent wait were inlined (it is not: it goes to the shim).
   This is why H1 and H2 below are ranked above H3.

## 5. (c) LOCK prefix / spinlock

`x86_lock_acquire()` (runtime/cpu_context.h, used by the lifter for LOCK-prefixed instructions) is a
global `test_and_set` spin with no `yield` and no owner. Checked the nine sampled functions for
LOCK prefixes (`instruction.bytes[0] == 0xF0`): **zero** in all of them (0x14080af40, 0x14082c810,
0x1409073c0, 0x1408d7b70, 0x140bf62a0, 0x140c03370, 0x14013f990, 0x140bf6a40, 0x140235ab0).
So the lifted LOCK serialisation is not what this thread is spinning on.

It also cannot deadlock: the lifter wraps **one instruction** at a time
(`lifter/pe_lifter.py`, `lift_function`: `x86_lock_acquire(); ...; x86_lock_release();` around a single
lifted statement, never around a call or a goto), so the lock is never held across another LOCK.
The worst case is a short livelock when two threads contend on a single CPU: the holder can be
preempted while the other spins with `memory_order_acquire`. That costs time, not a hang, and a
thread that is spinning would show a very small PC range. Keep it as an explanation only if a PC
sample ever lands inside `x86_lock_acquire` (host symbol `_ZN7outlast15x86_lock_acquireEv`).

## 6. (d) Normal long work or an infinite loop?

Evidence for "still making progress, but never finishing a frame": the samples spread over **eight**
different functions. A single stuck loop keeps the PC in one function. Spreading over the per-primitive
draw helpers (0x14082c810 indexed range, 0x1408d7b70 transformed run, 0x140c03370 state bind,
0x140bf6a40 resource create, 0x140bf62a0 stream unbind) means the thread is *executing a display list*, i.e. it
is inside an outer loop over draw items that never ends, or the list is enormous.

Evidence for "not normal": 12,000 successful handshakes (main thread signalled each frame) and then
nothing for 15+ s. Normal level-reset work would still signal the main thread between steps.

Judgement: **an unbounded amount of drawing, not a tight infinite loop in 0x14080af40.** The most
likely mechanism is a container whose count grows or never drains while it is being walked, so the
outer draw loop re-enters the per-primitive helpers forever. The three concrete candidates are H1-H3
below. H4 (stub getters) can *cause* such a state (e.g. "the renderer thinks the device state is
wrong and re-flushes every primitive"), but no direct read of a stubbed getter was found in these
nine functions.

## 7. Ranked hypotheses and the smallest change to test each

**H1 (best). 0x1409073c0's iterator loop never advances.**
Loop at 0x1409075d2, key advanced by `call 0x140588fc0` (0x1409075c1), exit compared with
`[holder+0x18]` at 0x1409075cf. If the sparse-set word array or its count is corrupt, the key stays
and the loop spins with no IAT call, which matches the log exactly.
*Smallest test:* in `0x140588fc0` (0xcc bytes, 0x140588fc0..0x14058908b) add a counter that logs
once every 1<<20 calls: `[r9+8]` (walk index), `[r9+0xc]` (mask) and `[r9+0x18]` (bits). One line in a
lifter override is enough; if the same triple repeats, H1 is proven.

**H2. 0x140235ab0's vertex loop runs over a corrupt vertex count.**
Loop at 0x140235d72; bound `[rdi+0x18]` (0x140235d6a), 4 vertices per pass.
*Smallest test:* log `[rdi+0x18]` and `[rdi+0x10]` once at entry to 0x140235ab0 (a 3-line prologue
patch, or a `[BUSY]`-style line every 65536 passes at 0x140235d72).

**H3. 0x14080af40's batch counts explode.**
Bounds `[rbx+0x70]`, `[rbx+0x80]`, `[rbx+0x90]` (0x14080b0f8, 0x14080b204, 0x14080b39d).
*Smallest test:* log the three counts plus `[rbx+0x68]` once per call to 0x14080af40 and compare two
consecutive lines: growth between calls = the array is being appended during the walk.

**H4. A stubbed D3D9 getter leaves an out-param unwritten and makes the renderer re-flush every
primitive.** `shims/graphics_vulkan_shim.cpp:1107-1135` (`stub_s_ok` for all Get*).
*Smallest test:* implement real return values for `GetTransform` (slot 45 / +0x168), `GetRenderState`
(+0x1d0), `GetStreamSource` (+0x328), `GetVertexShader` (+0x2e8) and `GetPixelShader` (+0x360) from a
small shadow copy of the last Set*, and log each first hit. Cheap, and it rules the whole class in or out.

**H5. The main thread's wait loop is fine, but its tick (0x140287380) can block.**
The loop starts with `call [0x1414603e8]` = KERNEL32!QueryPerformanceCounter (0x140c542ea);
0x140c54307 calls 0x140287380 inside `while (!wait(100))`; 0x140287380 is only 0x92 bytes and calls
**0x1400a9650** (the error/report helper) and 0x1400aa300. A tick that reports an error every pass
would make the loop expensive, but each pass also goes through the event wait (IAT), and the IAT count
was flat, so this cannot be the 15 s stall unless the counter is wrong.
*Smallest test:* print the two IAT counters next to the wait loop; if they move during the stall, §4.3
is wrong and the main thread is the spinner.

**H6. Normal slow work ("resetting level").** Cannot be excluded from static reading alone: 15 s of
per-primitive progress is exactly what a huge display list looks like.
*Smallest test:* count completed frames (the existing `frame` value) and compare with the draw count.
If draws grow and frames do not, it is H1-H3; if both grow slowly, it is H6.

## 8. Limits of this audit

- No runtime sample of tid 1022's guest RIP was available, so "which of the two call sites inside
  0x14080af40" (+0x7d8, +0x1618 host offsets) is not mapped to a guest address here. That mapping
  needs the lifted `.so` and its symbol table.
- Host offsets cannot be converted to guest addresses without the built `liboutlast.so`; guest VAs
  above are from the PE only.
- The claim "no list walk in 0x14080af40" covers every direct and indirect branch in its 0x5ce bytes
  (350 instructions); it does not cover code reached through its six device virtual calls
  (five at vt+0x410, one at vt+0x318).
- The sparse-set iterator 0x140588fc0 was read as a bitmask walker from its instruction pattern; its
  C++ meaning (component set vs. texture set) is not proven.
