# AUDIT2 — Main menu load freeze (read-only investigation)

Scope: static disassembly of `binaries/OLGame.exe` (llvm-objdump, Intel syntax) plus the
logs on the device (`/sdcard/Outlast/iat_trace.log`, `iat_trace_prev.log`, `app_events.log`,
`exit_reason.txt`). No source file was changed. No APK was built and no run was made here.

Confidence labels: **high** = disassembly or log line proves it; **medium** = strong
indirect evidence; **low** = plausible, not proven.

---

## 0. Two corrections to the brief, from the log

### 0.1 Event 0x7685 was created and signalled many times

`iat_trace.log:26544-26545`:

```
[CreateEvent] h=0x7684 tid=1001 ret=0x1400f9a67 unsignaled auto
[CreateEvent] h=0x7685 tid=1001 ret=0x1400f9a67 unsignaled auto
```

Both events are created together by the **main thread** (tid 1001), auto-reset, right after
`### --- Resetting level dlc_mainmenugame` (line 26543). They are the two slots of the wait
object, not a global engine event.

The wait log for tid 1001 contains 24,669 lines:

* 12,583 waits on `0x7685`
* 12,086 waits on `0x7684`
* interleaved in blocks (`grep "WAITING] tid=1001"` distribution)
* the last waits are on `0x7684` (lines 7539416, 7539488, 7539552)

`iat_trace.log:7532523` onward:

```
[HEARTBEAT] frame=334004160 total_iat_calls=189443931 rss_mb=596 fps=265890 last_api=USER32.DLL!GetMessageW
...
[WAITING] tid=1001 h0=0x7685 ... signaled=0 ms=0x64
```

So the handshake works: the main thread alternates between the two events ~12k times. The
freeze is the **last** buffer never coming back, not "0x7685 is never set". The brief's
"loops forever on 0x7685" holds only for the first stall sample in `iat_trace_prev.log`; in
this run the final wait is on `0x7684`.

### 0.2 The log ends at a user stop, and the stall is measurable

`exit_reason.txt`: `reason=10 ... desc=[REMOVE TASK] remove task` (10 = USER_REQUESTED).
`app_events.log` ends with `onPause` / `surfaceDestroyed`. So the "forever" is the time until
the task was removed.

Before that, progress really stops:

* `total_iat_calls` stays at **189,443,931** from line 7532523 to 7539544 (65 heartbeats,
  ~15 s at 240 ms/heartbeat), while `frame` keeps rising to 334,191,120.
* That is the useful fact: **no IAT call at all for 15 s**. The guest is running pure lifted
  code. `[BUSY]` at the same time: `memset=6 memcpy=2` (line 7539553). There are no
  "millions of memset" during this stall. The 1.5M `memcpy`/320k `memcpy` bursts are earlier,
  during package and shader-cache loading (e.g. line 26540: `memcpy=320567`).

`[SETEVENT]` is capped at 4,000 lines (last one `h=0x6fb0`, line ~17150) and 0x7684/0x7685
were created at line 26544, so the log cannot show their signals. That cap is itself a
finding (see 5.6).

---

## 1. Q1 — the call at `0x140279eb8`, `call [r10+0x2c8]`

### 1.1 The global and the object

`0x140279e8a`:

```
mov  rcx, [rip+0x1d8121f]   ; 0x141ffb0b0
mov  r10, [rcx]             ; r10 = vtable
...
call [r10+0x2c8]            ; rdx=1, r8d, r9d, [rsp+0x20], [rsp+0x28]
```

`0x141ffb0b0` has exactly **one store** in the whole image, at `0x1401b3533`:

```
1401b3503: mov ecx, esi
1401b3505: call 0x140bf1df0
...
1401b3533: mov [rip+0x1e47b76], rax   ; 0x141ffb0b0
```

`0x140bf1df0` allocates `0x10584` bytes (`mov ecx,0x10584; call operator new`) and calls the
constructor `0x140bef220`. The constructor stores the vtable at `0x140bef25c`:

```
lea rax,[rip+0xe221bd]   ; 0x141a11420
mov [rcx], rax
```

Object: the **render device** (0x10584 bytes, vtable `0x141a11420`), created at renderer
init/reset by `0x140bf1df0` (D3D9 path; the alternatives `0x140c060d0` and `0x140c1bc80` feed
the same store). Confidence: **high**.

### 1.2 The slot

`0x141a11420 + 0x2c8 = 0x141a116e8`, and the entry there is `0x140bed210`.
(Vtable index 89. `findptr(0x140bed210) == 0x141a116e8`, self-consistent.)

`0x140bed210` is a small 2D primitive draw:

```
mov edi, edx                       ; flag
cmp [0x14200a3e0], 0
cmovne edi, eax
test edi, edi
je  ...
mov eax,[rsp+0x70]                 ; caller's 5th/6th int args
mov rcx,[rcx+0x98]                 ; device wrapper
mov [rsp+0x20], r8d                ; build a 4-float vertex
mov [rsp+0x24], r9d
mov [rsp+0x28], eax
mov [rsp+0x2c], ...
mov rax,[rcx]
lea r8,[rsp+0x20]
mov edx,1
call [rax+0x168]
...
call 0x140bec7d0                   ; build/update the mesh (0x140 + 0x1d4, 0x46c)
mov rcx,[rbx+0x98]
mov r8,[rcx]
mov rdx,rax
call [r8+0x158]
```

### 1.3 What it reaches in our build, and whether it can hang

* `0x140bed210` is **lifted guest code**. It contains no backward branch; every path reaches
  `ret` at `0x140bed2bb`. It is not a loop and not a stub.
* The calls `[dev+0x168]` and `[dev+0x158]` are virtual calls on the object at `[this+0x98]`.
  That object is a game-side wrapper, not the `IDirect3DDevice9` we hand out: for an
  `IDirect3DDevice9`, `+0x168` is index 45 = `GetTransform`, which writes a 64-byte matrix,
  but the caller passes only a 16-byte buffer at `[rsp+0x20]` with the frame cookie at
  `[rsp+0x30]`. So the layout is the wrapper's, and those two calls stay in guest code.
  Confidence: **medium-high**.
* Consequence: this slot returns to the caller. It can spin only if its *caller* calls it in a
  loop (question 2). It is not a "stub that never returns". Confidence: **high**.

The `r10` object itself is never NULL in this run: the crash path that used to dereference a
bad `0x141ffb0b0` is gone; the store at `0x1401b3533` executed (the render device exists; the
`D3D9.CreateDevice` line appears twice in the log).

---

## 2. Q2 — the memset/spin chain `14027d834 → 140897498 → 1408ef9da → 1408f0d12`

### 2.1 What the frames are

Reading the stack deepest-first and mapping each address to its containing function:

| return address | in function | calls, at that point |
|---|---|---|
| `0x140897495` | render-thread frame function (`0x140896c..`) | `call [r10]` — GFx/UI draw callback |
| `0x1408ef9d4` | batch walker | `call [rax+0x488]` |
| `0x1408f0d0d` | big batch builder | `__security_check_cookie` only on this path |
| `0x1408f0cc6` | same function | `call 0x1408efa40` (mesh emit) |
| `0x1408f0c58` | same function | loop `cmp esi,r13d; jl 0x1408f0c02` |
| `0x1408f0c7e` | same function | loop `cmp r14d,r13d; jl 0x1408f0850` |
| `0x1408a6410` | 0x40-byte struct ctor | inline, no call |
| `0x1408d0cf8` | thin pump (`rcx=[rcx+8]; call 0x1408d0be0`) | |
| `0x1408c5...` | GFx render command code | |
| `0x14027c79a` | caller | `call 0x14027bca0` |
| `0x140279eb8` | canvas draw | render-device slot `+0x2c8` |

So: the render thread walks a **batch/command list** (the function that ends at
`0x1408f0d2c`), loops over primitives, and each primitive goes through the canvas code that
ends in `0x140bed210`.

### 2.2 The loops and their exit conditions

`0x1408f0c02..0x1408f0c5b`:

```
...
1408f0c53: inc esi
1408f0c55: inc rdi
1408f0c58: cmp esi, r13d
1408f0c5b: jl 0x1408f0c02
```

`0x1408f0c7e`:

```
1408f0c74: mov eax,[rsp+0x60]
1408f0c78: inc eax
1408f0c7a: mov [rsp+0x60], eax
1408f0c7e: cmp r14d, r13d
1408f0c81: jl 0x1408f0850
```

The bounds are `r13d` (element count, from the batch object; saved at `[rsp+0x3c]`) and
`r14d` (pass counter). The loop body calls `0x1408efa40` / `0x1408eece0` and then the canvas.
**Neither bound comes from a shim return value.** The loop is not gated by `S_OK`, a
`WaitForSingleObject` result, a file, or a D3D result. It terminates when the count is
reached. Confidence: **high** (for these two loops).

This matches the samples: thread 1022 appears at different PCs across heartbeats
(`0x140640311`, `0x1408a6410`, `0x140bf7d63`, `0x1408d4d33`, `0x140711e23` in
`THREADSTACK] tid=1022` lines), so it is moving through the frame, not stuck at one
instruction. And the pair of events cycled 12k times, so this whole chain completed 12k
times. The chain is therefore **not** an unconditional infinite loop.

### 2.3 So what stops it at the end?

The stall starts right after the actor reset for `dlc_mainmenugame` (`iat_trace.log:26543`)
and the first waits of the main thread (`28127`). From the stall on, 1022 makes **no IAT
calls** for 15 s. Either it is in a pure-guest loop inside one of these bounded loops with a
corrupted bound, or in a guest-only helper called from them.

Two candidates, both **low** confidence, and how to discriminate them:

1. **Corrupt element count.** `r13d` is loaded from the batch object. If an upstream shim
   getter returns `S_OK` without writing its out parameter (all unassigned D3D9 device slots
   do exactly that, `graphics_vulkan_shim.cpp:1107-1135`), a stale count/pointer in the batch
   object can make `jl` run for ~2^31 iterations. The loop then makes no IAT call, exactly as
   observed.
2. **Guest-only list walk.** A command list whose "next" pointer points back into the list
   (self-referential) would also make no IAT calls. Nothing in the log shows such a pointer.

I cannot separate these statically: the loop bound lives in an object built at runtime. The
one measurement that settles it is the guest RIP of thread 1022 during the stall (it is not
logged today — `outlast_dump_thread_stacks` only scans saved return addresses, and a loop
between calls leaves the same return addresses in place).

Also note: the 12k-fold alternation proves the produced/consumed protocol is right, so a
"missing initial signal" theory is out.

---

## 3. Q3 — who must call `SetEvent` on `0x7685`, and `0x601e`

### 3.1 The wait side

`0x140c541c0` (`iat_trace.log` stall registers: `rbx=0x14201fda8`, `rcx=0x7685`, `rdx=0x64`,
`ret=0x1400f9aae`):

```
140c541d9: movsxd rax,[rcx+0x10]        ; slot index
140c541dd: mov    rcx,[rcx+8*rax]       ; slot object  (this + 0 / +8)
140c541e1: mov    rax,[rcx]
140c541e4: call   [rax+0x18]            ; prepare
...
140c542c5: mov eax,[rbx+0x10]           ; flip index AFTER a successful wait
140c542cf: jge ...
140c542d8: mov [rbx+0x10],eax
140c542f8: mov rax,[rcx]
140c542fb: mov edx,0x64
140c54300: call [rax+0x28]              ; wait 100 ms -> eax != 0 means signalled
140c54305: jne  0x140c54323             ; done
140c54307: call 0x140287380             ; GFx tick while waiting
```

The static object is `0x14201fda8` (global `0x14201fcd0 + 0xd8`), with two slot pointers at
`+0`/`+8` and the index at `+0x10`. The index is flipped **only when the wait returns
non-zero**, which is why a single missing signal freezes the frame loop. Confidence: **high**.

### 3.2 The notify path `0x140c53b70`

```
140c53b70: test rdx,rdx
140c53b73: je   ret
140c53ba3: call [TryEnterCriticalSection] ; 0x141460400
...
140c53bb7: mov rcx,[rsi+8]
140c53bbb: mov rax,[rcx]
140c53bc1: call [rax+0x20]               ; notify with payload rdx
140c53bc8: call [LeaveCriticalSection]
```

It is **not called directly anywhere** in the image (no `call 0x140c53b70`). Its address is
slot 36 of the vtable at `0x141a58430` (`findptr(0x140c53b70) == 0x141a58550`, vtable start
`0x141a58430`, index 36). So it is reached only through that interface, and it notifies the
object at `[this+8]`, it does not touch the slot events directly.

The primitives that really call `SetEvent` on an event object are in the FEvent family:

```
140e23d80: mov rcx,[rdx+8]               ; FEvent::wait(INFINITE)
140e23d84: mov edx,-1
140e23d87: jmp WaitForSingleObject

140e23d90: mov rcx,[rdx+8]               ; FEvent::trigger
140e23d94: mov byte [rdx+0x10],0
140e23d98: jmp SetEvent
```

### 3.3 Answer

* The thread that must signal the slot event is the **producer of that buffer**, i.e. the
  render/UI producer. In this run that is **tid 1022**: it is the only busy thread, its stack
  is the GFx batch walk that ends in the render-device tile draw (`0x140bed210`), and all
  other workers are parked on events.
* What must happen first: 1022 must finish the batch walk (`0x1408f0d12` returns) and reach
  its post/notify step for the slot it filled. It does not: after the stall it makes no IAT
  call at all, so it never reaches `SetEvent`.
* Does 1022 reach `0x140c53b70`? **No evidence that it does.** There is no direct call to it,
  it belongs to a different interface vtable, and none of the 1022 stack samples contain a
  return address in `0x140c53xxx`. So `0x140c53b70` is probably the game-side "post command"
  path, not the fence trigger. Confidence: **medium**.
* `0x601e`: created by tid **1016** together with the whole `0x6000..0x601a` worker-event
  batch (`[CreateEvent] h=0x7600+ ...` at line 18239 is the other batch; `0x601e` is from the
  worker pool init). tid 1016 waits on it inside the worker loop: stack `+0x30:0x140047636`,
  and `0x140047633: call [rax+0x28]` with `edx=-1` on `[rsi+0x6c]`. Its setter is the pool
  owner when it queues work. The main thread never gets there because it is inside the fence
  wait, so `0x601e` is a **symptom**, not a cause. Confidence: **medium-high**.

---

## 4. Q4 — the MISSED CALL at `0x140ae4c35`

Log (`iat_trace.log:7532620`, repeated with counts ×1..×4096 at the very end):

```
[MISSED CALL] target=0x0          from=0x140ae4c29 rcx=0x20 rdx=0x0
[MISSED CALL] target=0x71a7a00000 from=0x140ae4c35 rcx=0x20 rdx=0x0
```

Code (`0x140ae4c10`):

```
140ae4c10: mov rdi,[rdx+0x20]        ; sub-object
140ae4c1e: mov rax,[rdi+0x20]
140ae4c22: lea rcx,[rdi+0x20]
140ae4c26: call [rax+0x10]           ; return 0x140ae4c29 -> target 0
140ae4c29: mov r11,[rdi+0x20]        ; 0
140ae4c2d: lea rcx,[rdi+0x20]
140ae4c31: call [r11+8]              ; return 0x140ae4c35 -> target 0x71a7a00000
140ae4c35: mov rcx,[rdi+0x78]        ; second sub-object
140ae4c39: test rcx,rcx
140ae4c3c: je   ret
140ae4c44: mov rax,[rcx+0x3c]
140ae4c4c: call [rax+0x10]
```

`rcx=0x20` at the call means `rdi = 0`: the object at `[rdx+0x20]` is NULL, so `[rdi+0x20]`
is `[0x20]`, which the lifted memory layer reads as 0. Both interface calls then dispatch to
0 (and to the garbage `0x71a7a00000`). This is exactly the "vtable call on a NULL object"
pattern. Confidence: **high** that the object is NULL.

Which object: `0x140ae4c10` is slot 78 of the vtable at `0x1419c2ad0`. That vtable is written
by the constructor at `0x140b6ade0` (`lea rax,[rip+0xe57cbd]; mov [rbx],rax`), which
allocates large buffers (`0x300000`, `0x1000000`, `0xa00000`, `0x200000`, ...) and calls the
base ctor `0x140e89ab0`. Its destructor `0x140b6a720` releases resources through the render
device (`[0x141ffb0b0]->vtable+0x758`) and frees the `+0x45a4/+0x45ac` members. This is a
big engine-side device (audio/stream or asset-cache class), and its `+0x20` sub-interface was
never constructed because that sub-object is only created by a later initialization step.

The repeats appear only at the end, during teardown after the task was removed
(`exit_reason` USER_REQUESTED), not before the stall. So I rank it **not causal** for the
menu freeze, but it will produce garbage during shutdown. Confidence: **medium** on the
"not causal" part.

---

## 5. Q5 — stubs and no-op D3D calls this chain depends on

| What | Where | Evidence | Effect on this chain |
|---|---|---|---|
| Every unassigned `IDirect3DDevice9` vtable slot returns `S_OK` and writes nothing (`stub_s_ok`) | `shims/graphics_vulkan_shim.cpp:1108-1135` (`for (auto& m : v.methods) m = com_method<&stub_s_ok>();`) | source; the only assigned slots are 0-2, 6, 13, 14, 17, 18, 23-29, 36-43, 59, 61, 86, 91, 106, 118 | Getters (GetTransform/GetRenderState/GetViewport/GetTexture...) return success with **untouched out-params**. This is the best candidate for corrupt renderer state; **medium** |
| No draw path | same, `methods[43] = clear`, `[17] = present`; no DrawPrimitive/DrawIndexed/PrimitiveUP/SetStreamSource/SetFVF/SetVertexShader handlers | shim has no `DrawPrimitive` symbol at all (`grep -rn DrawPrimitive shims/`) | Tiles go through guest wrappers and then vanish. Black menu, but no hang proven here; **high** that nothing draws |
| `Present` does not block or pace | `graphics_vulkan_shim.cpp:277-289`, `d3d9_dev_present_impl` | source | The render producer can free-run; matches `fps=265890`; **high** |
| `Clear` implemented, `color` from `[rsp+0x28]` | `graphics_vulkan_shim.cpp:247-271` | source; log `D3D9.Clear` from previous runs | Works; not a blocker |
| `D3DXMatrixInverse` implemented | `graphics_vulkan_shim.cpp:1319,1438` | source; appears in `[BUSY]` at line 7539561 | OK |
| `GetMessageW` returns `WM_NULL` after 4 ms | `shims/user32_shim.cpp:79-93` | source; tid 1018 `calls=50306 idle_ms=0` | Makes the window thread spin; **not** this chain |
| `SetEvent` tracing capped at 4000 total | `shims/kernel32_shim.cpp` (cap block at `shims/kernel32_shim.cpp:496-499`) | `grep -c SETEVENT` = 4000, last `h=0x6fb0` | Hides the 0x7684/0x7685 handshake; **high** |
| `OpenEventW` always NULL | `shims/kernel32_shim.cpp:675` | STUBS.md; source | Named-event lookups fail; no evidence this chain uses it; **low** |
| Unknown handle treated as signalled | `shims/kernel32_shim.cpp:352-357` | source | Would cause fast loops, not this 100 ms timeout loop; **low** |
| `lock`-prefixed ops previously non-atomic | `lifter/pe_lifter.py:637` | fixed in `2058e16` | not a factor now |
| Steam shim never registered | `shims/steam_api64_shim.cpp` (no `register_shim`) | the file defines only the functions; no registry call | unrelated to UI stall |
| `_CxxThrowException` aborts | `shims/msvcr100_shim.cpp:183` | source | would crash, not hang |

---

## 6. Ranked list — 5 smallest code changes most likely to unblock

These are ordered by expected value per line of code. Items 1 and 2 are measurement first, so
the next run is decisive; 3-5 are small behavioural fixes.

1. **`android-shell/app/src/main/cpp/outlast_entry.cpp` — `outlast_dump_thread_stacks` /
   the stall block: also save and log the guest PC of every running worker, not only main.**
   Today only the main `CPUContext*` is sampled (`g_main_ctx`), and workers are shown by
   stack scan. Add a `g_last_guest_pc[tid]` write in `dispatch`'s per-instruction entry (or
   in the wait shim's caller) and print it for the busy thread. Without this, the 1022 spin
   cannot be located; with it, the loop address is immediate. Smallest change with the
   highest diagnostic value.

2. **`shims/graphics_vulkan_shim.cpp` — `d3d9_create_device`: give the output-writing getters
   real bodies (at minimum slots 44/45 Set/GetTransform, 48 GetViewport, 38 GetRenderState,
   44 GetTexture/65 SetTexture already a setter) that zero/initialise their out structs
   instead of leaving them untouched behind `S_OK`.**
   The renderer reads these structures every frame; a success return with uninitialised
   memory is the most plausible way a data-bounded batch loop gets a huge or self-referential
   bound. Implement as `memset(out, 0, sizeof(...))` plus identity matrix, not as a full
   backend. This is the one stub fix that can plausibly change the freeze.

3. **`shims/kernel32_shim.cpp` — `SetEvent`: log the first 8 signals *per handle* in the
   `0x7600-0x76ff` range, independent of the global 4,000-line cap.**
   This makes the next run answer "was 0x7684 ever set after the stall, and by which tid"
   directly, and confirms or kills the producer theory. ~10 lines.

4. **`lifter/overrides.json` — add `0x140ae4c10` as a "return 0" override.**
   Removes the 4,096-per-heartbeat NULL-vtable dispatches during shutdown and removes one
   source of noise/garbage from teardown. Cheap; does not fix the menu, but makes the next
   log readable and prevents cascade damage from the NULL sub-object.

5. **`shims/kernel32_shim.cpp` — `OpenEventW`: return a real synthetic handle for the named
   events UE3 looks up (or at least a non-NULL fake with `EVENT` kind) instead of always
   NULL.**
   Small, and removes a class of "sync object silently missing" failures. No log line proves
   the menu path uses it, so this is last.

Not recommended as a "fix": forcing `WaitForSingleObject` on `0x7684/0x7685` to return
signalled. It would advance the main thread into a renderer whose state is already wrong and
only move the freeze.

---

## 7. What I could not verify

* No APK build and no device run here (no NDK), so all runtime statements come from the
  existing logs.
* The guest RIP of tid 1022 during the final stall is not recorded by the current build. The
  "which loop" question (2.3) stays open until item 1 above is in a run.
* The class names of the two big engine objects (render device `0x141a11420`, device at
  `0x1419c2ad0`) are not recoverable: the image carries no MSVC RTTI (vtable-8 is 0 or a
  non-locator pointer), and the PE has no public symbols beyond generic `FUN_` names.
