# Cleanup list (do AFTER the game reaches the menu / runs stable)

Rule: keep crash report (crash_last.txt) as a cheap always-on feature; everything else goes off or is deleted.

## Remove or turn off
1. IAT trace logging (outlast_trace_iat, g_iat_ring, per-call counters, iat_trace.log writes) - make off by default, behind a flag.
2. [MISSED CALL] logging + [BADOBJ] dump in outlast_entry.cpp (keep a cheap counter only).
3. Probes: lifter/probes.json + runtime/guest_probe.cpp + probe_hit() calls in lifted code. Empty probes.json, then delete probe code. Needs a re-lift.
4. PC sampler: outlast_sample_thread_pcs, SIGUSR2 handler, [PCSAMPLE] (kernel32_shim.cpp).
5. Stall detector dumps: wait dumps, thread/stack dumps, [STALL] (outlast_entry.cpp, kernel32_shim.cpp).
6. Heartbeat dumps: [HEARTBEAT] every beat; the D3DSTUB / D3DSTATE / D3DRES / D3DREC / D3DSHADER dump calls; stub_counted<I> per-slot atomic counters in graphics_vulkan_shim.cpp (use plain stubs).
7. [FileNotFound] raw-path trace lines (kernel32_shim.cpp) - keep errors only.
8. app_events.log extras and the fps counter text from our Vulkan loop (replace with real game fps).
9. Recorder: d3d9_recorder per-draw recording is needed until the Vulkan backend consumes it; then trim kMaxDrawsPerFrame and stats.

## Performance (not diagnostics but do later)
- Replace the global LOCK spinlock (x86_lock_acquire) with per-address striped locks.
- Heap tagging is already off (manifest); keep it off.
- Consider -O2/-O3 and LTO for lifted shards.

## Temporary workarounds to revisit
- lifter/overrides.json stubs (PlatformInterface getters, font-by-name 0x140b8b4e0, 0x140b60090).
- EH phase 2 (--eh / -DOUTLAST_GUEST_EH=1) is off; test then remove overrides.
