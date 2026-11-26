# Go/no-go gates

Decisions on the port's go/no-go gates (the milestones in `DESIGN.md`), with the evidence and the conditions each one carries
forward. Every decision was checked by an independent review before it was taken.

## 2026-11-24: M0, M1 and M1.5. Decision: proceed to M2a

| Gate | Verdict | Evidence |
|---|---|---|
| M0 | PASS | Our own RADV title on the console: 600/600 frames at 1080p@59.94 over `VK_KHR_display`, 60.10 fps, worst interval 16.8 ms, 0 acquire or present failures. Clears only: no draw or shader yet. |
| M1 | PASS with conditions | `DESIGN.md` section 2.6: criterion peak 5.22 GiB, wide 5.88 GiB, macOS footprint 6.83 GiB, over 77 min. Opening area only: the only save was a new game's first minutes. |
| M1.5 | PASS with conditions | Probe on the console: 12,096 MiB direct memory in all at flexible 640 MiB, 11,933 MiB free after RADV started; an 8 GiB section backed in 64 KiB units in 0.4 s at 512 CPU page-table units a GiB (peak 4,708 of 16,384); a host-pointer import of an alias view works for GPU fill and copy; `mprotect` of 16 KiB median 28.7 us, p99 44.6 us; everything released. No panic, page-table warning, GPU fault or filesystem error in the kernel logs. |

**Budget on the console** (GiB): wide 5.88 + runtime heap and driver ~0.96 + eboot ~0.25 ≈ **7.1** with lazy backing;
**10.3** at the guest bound (the fixed heap, 8.08 GiB mapped) with eager backing, against **11.65** free. Page tables are not a
constraint: 9-10 GiB mapped at 64 KiB is 4,608-5,120 of 16,384 CPU units. Write tracking costs about 0.05 ms a frame at
M1's rate (1.8 calls, 0.9 faults a frame).

**Corrections to the earlier figures.** 11,712 MiB (11.44 GiB) is Pit Stop's figure at flexible 1,024 MiB; this console
measures 12,096 MiB in all at 640 MiB and 11,933 MiB free after RADV starts. The plan's "11.7 GiB" was 11,712 MiB. The
44 us `mprotect` figure is Pit Stop's; this console's median is 28.7 us and its p99 44.6 us.

## Conditions carried forward

1. **Eager backing is the design case** (superseded by the M5 decision below). Lazy backing and releasing texture storage
   are margin, not budget. The island bound leaves about 1.3 GiB for host-image growth, RADV and fragmentation.
2. **Island-scale measurement gates M2b/M3** (not M4): a played save or a session across several areas, plus a RomFS
   texture-format scan (ASTC or not). Judge on the *wide* sum plus measured overheads against 11.65 GiB free, with a line
   of about 8.5-9.0 GiB, not 9.5. Add residency at 64 KiB granularity to the census.
3. **Probe before relying on lazy backing:** fault-driven 64 KiB mapping, the cost of delivering a write fault, kernel
   copy-out into an unbacked page, `mprotect` with many threads running, churn at 2 calls and 1 fault a frame.
4. **M2a/M2b:** malloc and stacks on direct memory with small measured stacks (69 guest threads × 64 MiB is 4.6 GiB
   reserved today); flexible memory is 640 MiB. Record the eboot's loaded size and which budget it draws on. Prove a
   graphics pipeline draw (M0 and M1.5 covered clears and compute only).
5. **M3:** import all ~42 pool chunks (~3.3 GiB) and census GPU page-table units and RADV overhead at each stage.
6. **Exit path.** Both titles ended with the system's `Exit spawn failed` / `CRASH KILL_END` sequence. Harmless for probes;
   the game needs a real exit so saves are flushed.
7. **Firmware.** Titles report system software 13.090.001 (the console runs 12.40 behind a version spoof); confirm once.
8. **Logs.** App titles cannot see `/data`; write logs to a path inside the sandbox or to klog only.

## 2026-11-24: M1.5b done (lazy backing and the write watch on the console)

Probe `tools/ps5/title/lazy_main.c` (branch `ps5-probe2`), console run of `dda625fd`: `M15B RESULT: PASS`. It answers
condition 3; M0 on the same branch proved a graphics pipeline draw (condition 4's last point: 722 of 64×64 pixels as
expected, 60.11 fps).

- **Lazy backing works.** A first touch of a reserved, unbacked range raises SIGSEGV; a handler that allocates and maps
  one 64 KiB unit and returns lets the access retry. 16,384 faults backed 1 GiB with no slowdown: median 8.4 us a fault
  (p99 11.3): delivery and return 5.4 us, allocate and map 2.9 us. Page tables: 1 CPU unit per touched 2 MiB, whether
  the 2 MiB is fully backed or holds one unit; no GPU units.
- **The kernel answers EFAULT instead of faulting** when a system call copies into or out of an unbacked page (`read`
  and `write` on a pipe or file, `clock_gettime`) or into a backed page armed read-only. libkernel getters that write
  from user space fault like ordinary code. So the runtime must back, and unprotect, every guest page a system call
  writes before making the call (as Pit Stop's `plat_mem_back` does).
- **A write fault on a watched page costs 34.8 us** (median; p99 89.8): 5.8 us of delivery and return, the rest the
  `mprotect` that releases the page. `mprotect` itself is bimodal, ~29 us or ~80 us.
- **`mprotect` costs grow with busy threads** (TLB shootdowns), 16 KiB median/p99: 28.7/33.7 us alone, 39.6/56.4 us with
  8 busy threads, 50.4/86.3 us with 32 (max 444 us).
- **Churn at M1's rate** (2 protection calls and 1 write fault a frame): 0.07 ms a frame (mean 71.7 us, p99 86.7 us).
  The write watch is not a frame-time concern at that rate.
- **Thread stacks.** The platform's `pthread_create` gives each thread a 2 MiB direct-memory stack and keeps them in a
  pool: 160 MiB was still held after 32 threads were joined. Count it in the budget (condition 4's small stacks).
- **Spinning threads starve the title.** The first run's 32 threads spinning without yielding starved the main thread
  and the platform's klog reader for minutes. The runtime's threads must not spin.
- **Exit.** Pit Stop's exit is the same `LoadExec("exit")`; `Exit spawn failed` / `CRASH KILL_END` is the shell failing
  to start a program called `exit` after a normal process end (condition 6 stands: flush saves before it). The launcher's
  close (`sceLncUtil*`) does not bind in our titles: the import stays at 0 (the second M0 run crashed calling it).
- **Logs.** The titles log straight to klog with `sceKernelDebugOutText`: the platform's stderr capture goes through a
  pipe and a reader thread, which loses its last lines when a title crashes (condition 8).

Lazy backing is therefore available, and condition 1 stands: eager backing stays the design case, lazy backing the
margin.

## 2026-11-24: M2a done

The runtime runs on the console without the game (branch `m2a-runtime`, merged at `76466ea5`). Title run on the console:
memory checks pass in 39 ms (1 GiB heap section backed eagerly, alias views, commit and decommit); display 1080p at
59.94 Hz; 1,200 frames at 59.94 fps, p99 16.72 ms; audio played 957,952 frames with 0 underruns and 0 device errors; pad
read 1,200 times; write watch caught the written page; the release freed the 1,024 MiB the checks held. The title closes
through `LoadExec("exit")` (the shell's `Exit spawn failed` line follows, as in condition 6).

M2b's build work (lift at the PS5 guest base, link `eboot.bin` with the game) starts now. Running the game on the
console waits for the island-scale measurement (condition 2).

## 2026-11-24: M3 boot runs go ahead before the island measurement

Condition 2 (an island-scale measurement before M2b/M3) protects the project's viability, not the console: if the game
runs out of memory on the console, our own title fails, and the kernel reclaims everything at exit. So M3's first runs
(boot to the title screen) go ahead now, with a census line in klog every few seconds and a memory guard that ends the
title cleanly before direct or flexible memory runs out. Playing on into an island waits for condition 2.

The M1b RomFS scan found no ASTC textures: 14,713 textures, 5.86 GiB stored, all BC1-BC7 or small uncompressed formats.

## 2026-11-24: the game's image is flexible memory (condition 4)

The game's first console run logged `[nxrt] start: flexible 366 of 640 MiB free; direct 12076 of 12096 MiB free` on entry to
`main`. The 286 MB eboot takes 274 MiB of the 640 MiB of flexible memory and no direct memory, as the small titles' lines
predicted (`DESIGN.md` section 2). 366 MiB of flexible memory is what the game's run has; every large allocation stays in direct
memory.

## 2026-11-24: M3 reached: the game boots to its title screen on the console

Branch `m3-boot` at `453edb3a`, eager backing, pool import (no pool copies), the game's own save. Stages on the console:
runtime 0.0 s, graphics 1.5, exefs 2.1, guest entry 2.1, nvn bootstrap 2.5, first frame 3.3, first prompt and title
screen 39.6 s; the run then ended 20 s later through `LoadExec("exit")`. Memory at the title: direct 1,553 MiB free
(1,471 at 55 s) with the 8 GiB heap backed eagerly, flexible 366 of 640 MiB free (the 286 MB image takes 274 MiB of it),
CPU page-table units 10,357 of 16,384 free. The earlier run without the save and with pool copies on bottomed at 888 MiB:
the copies cost about 1.1 GiB. Lazy backing (built, off in this run) is the next step for the island margin.

## 2026-11-24: M4 goes ahead with an unattended walk; the island run comes later

Decision with the owner: M4 runs unattended on the console from the furthest save the Mac runs reached (the open Withered
Wasteland), with the runtime's own scripted input, lazy backing and a census for 60 minutes. The island-scale measurement
(condition 2) is deferred to a separate run once a save with a built-up island has been played. Until then the island's
memory is not measured: lazy backing (about 3 GiB of margin), the low-memory notice and the memory guard are the protection.

## 2026-11-24: lazy backing works on the console

`m4-play` with the view-coverage fix (`bfd62cc5`), lazy-test profile: title screen at 41.5 s with direct memory 5,061 MiB
free (eager: 1,553). The fault self-test confirmed the kernel fills the trap number and error code (read of an unmapped
page: trap 12 err 0x4; write to a read-only page: trap 12 err 0x7). The earlier lazy crash was `map_piece` mapping a unit
into section views that start above it (the GPU pool imports' private views), so the kernel refused and the write reached
the crash handler.

## 2026-11-24: M4 unattended walk: 60 minutes of play on the console

Eager backing, the furthest Mac save (Withered Wasteland), the runtime's scripted input over a route M1d walked. Title
screen at 39.1 s, then 3,600 s of play; the run ended on its timer through `LoadExec("exit")`. Frame time p50 33.3 ms
(the 30 fps cap) in every 10 s window, p99 above 40 ms in 3 of 363 windows; worst single frame 3.1 s (loading); 13 hitches
logged in the hour. Direct memory flat at 960-1,010 MiB free after the first minute; flexible 366 of 640 MiB; no crash,
freeze, memory warning, panic or GPU fault. The island-scale run waits for a played island save (see above).

## 2026-11-24: M5: a locked 60 at 4K is the PS5's default

Eight console runs of the same 10-minute walk (eboot of `94748dfe`, `DESIGN.md` section 5) held 59.5-59.9 fps with vsync and
no frame limit. At 3840x2160 with the scene at full size the GPU was busy 8.0 ms of the 16.7, and direct memory bottomed at 2,574 MiB free
with the 12 GiB lazy-backed budget (floor 600). Decision: the title's defaults are a 4K output with the scene's resolution
following the GPU (50-100 %), a locked 60, the Switch 2 picture with 4x anisotropic filtering, and the 12 GiB lazy budget. FSR 1 is
off (1.1 ms of GPU) and stays in the settings (later hidden with the other tuning rows, `HostProfile::fixed_tuning`). `present_ahead = 2` and `compute_shadows = 0` are rejected. Missed refreshes
(42-243 a run) come from the game's own frame running long in busy views; the camera-pan stress run measures them next.

## 2026-11-25: overnight console results

- **Thread priorities (m5c, not merged):** bench60 261 missed refreshes against a 99 baseline, bench4k 223 against 73.
  Mapping guest priorities with scePthreadSetprio made pacing worse; parked.
- **RADV from source:** the M0 title built against the source RADV ran 600/600 frames at 60.11 fps, identical to the
  prebuilt archive. The prebuilt path is removed.
- **HDR10:** the test TV takes HDR (VideoOut dynamic range 2). The game outputs HDR10 at 4K with the system's
  calibration (peak 981 nits); title at 39.4-41.5 s; boot screenshots written as SDR PNGs only on consoles.
- **Upstream 0.17.5 merged:** title at 39.4 s and an 8-minute 4K walk with no crash.
- **scene_auto counts the render thread (merged):** High picture at 4K: 59.7 fps, 159 missed, scene 85-95 % (median
  90 %), against 59.0 fps and 580 missed at a fixed 4K.
- **submit_thread (profile only):** render replay 12.1 -> 5.0 ms, but 342 missed against 211 at 60; kept for 120 Hz.
- **4K factory with HDR on:** 59.6 fps, 211 missed (earlier SDR 4K runs: 73-102); the HDR output pass or run-to-run
  noise, to be separated.

## 2026-11-25: the cost of HDR output (same eboot, A-B-A-B)

eboot 76d4ef50, bench4k walk, 600 s each, HDR (factory, the TV takes HDR10) against `[hdr] mode = off`:

| run | output | fps | missed refreshes | GPU busy ms | present pass GPU ms |
|---|---|---:|---:|---:|---:|
| A1 | HDR10 | 59.7 | 129 | 8.11 | 0.302 |
| B1 | SDR | 59.7 | 115 | 8.04 | 0.282 |
| A2 | HDR10 | 59.6 | 200 | 8.22 | 0.306 |
| B2 | SDR | 59.7 | 141 | 8.07 | 0.281 |

The HDR output pass costs about 0.02 ms of GPU a frame. The HDR-SDR gap in missed refreshes (mean 165 against 128)
is smaller than the gap between the two HDR runs (71): run-to-run noise. HDR stays on by default where the TV takes it.

## 2026-11-25: upstream 0.17.6, shaders from any computer, one submission per frame, 120 Hz

0.17.6 build, bench4k walk, 600 s each (render replay = the render thread's replay of a frame; submit = its share in the
console's submission call):

| run | change | fps | missed refreshes | GPU busy ms | render replay ms | submit ms | present ms |
|---|---|---:|---:|---:|---:|---:|---:|
| 1 | none (shaders translated as on a Mac, `--host moltenvk`) | 59.8 | 80 | 8.11 | 12.24 | 6.94 | 3.76 |
| 2 | shaders translated as on Windows and Linux (`--host desktop`) | 59.7 | 129 | 8.29 | 12.52 | 7.11 | — |
| 3 | `[nvn] submit_batch = frame` | 59.7 | 133 | 8.21 | 3.89 | 0.05 | 9.15 |
| 4 | `submit_batch = frame`, `submit_thread = true`, `one_submit = on` | 59.4 | 341 | 8.30 | 3.94 | 0.00 | 7.02 |

- **Shaders from any computer.** A cache translated the way Recompia does on Windows and Linux (full precision, geometry
  shaders, float64) runs as the Mac's does: no missing shader, no error, about 0.2 ms more GPU a frame. Step 1 of
  `PLAYERS.md` may run on any computer.
- **One submission per frame** takes the cost out of the console's submission call (3,341 ms of it per 10 s in 7,223
  calls against 18 ms in 1,203), but the GPU then gets each frame only at its present and starts it later: pacing is
  worse at 60 Hz (p99 frame 29 ms against 19). At 60 the factory way stays. It is the candidate for 120 Hz, where the
  render thread's time is the limit, with a middle setting (`submit_batch = N`) to try there.
- **The Refresh Rate row** (Settings > Display, `[display] refresh_rate`): at 120 on a 60 Hz TV the WSI reported 119.88 Hz
  not offered and presented at 59.94 Hz; `scene_auto` held 16.7 ms and the submit thread stayed off; title screen at 39.5 s.
  120 Hz itself waits for a TV that takes it.

## 2026-11-25: what makes a frame late at 60 Hz

**Frame trace** (`[prof] trace` with `trace_after_s = 110`, 50 s of the 4K walk, 66 late frames of 3,278): in a late frame
the game's five job workers each work about 1.7 ms more at once (busier views: culling, LOD, draw building), and the game's
main thread sleep-polls until they finish (7.95 ms of sleeps against 4.76 ms in a frame on time). Their waits stay short:
the extra time is the game's work, not the runtime's. Over the 52 ten-second windows of each 0.17.6 run, the missed
refreshes follow the game thread's time (correlation 0.70 and 0.77), not the render thread's (-0.19, 0.00).

**Thread placement A-B-A-B** (the runtime's background threads on one core of their own; the experiment's switch, `[threads] placement = split`, was removed after it):

| run | placement | fps | missed refreshes | p99 ms | worst frame ms |
|---|---|---:|---:|---:|---:|
| A1 | off | 59.6 | 183 | 19.6 | 35.8 |
| B1 | split | 59.8 | 83 | 19.0 | 50.3 |
| A2 | off | 59.8 | 67 | 19.1 | 29.2 |
| B2 | split | 59.7 | 127 | 19.7 | 44.4 |

Rejected: the gap is inside the noise between two identical runs, and the worst frames grew. The game's work in busy views is
what remains; the render thread's submission cost (section above) is the next lever, for 120 Hz.

## 2026-11-25: the render thread's submission cost is the driver's kick

`tools/ps5/radv/recompia-submit-kick.patch` counts, in the 10-s `radv/ps5 submissions` line, the submissions that start while
the winsys's kick thread is inside `sceAgcSuspendPoint` (`agc_busy_calls`, `agc_busy_ms`), and adds a policy
(`[gfx] ps5_kick = idle`: kick only when the GPU had nothing outstanding, with a rescue kick when the marker does not move):

| run | kick | fps | missed | p99 ms | GPU busy ms | render replay ms | submit ms | time in SubmitDcb, s |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| A1 | always | 59.9 | 44 | 18.8 | 7.57 | 11.08 | 6.55 | 257.8 |
| B1 | idle, rescue after 1 ms | 59.4 | 341 | 20.0 | 8.22 | 5.36 | 0.30 | 4.3 |
| A2 | always | 59.8 | 91 | 18.9 | 7.95 | 11.88 | 6.79 | — |
| B2 | idle, rescue after 0.2 ms | 59.4 | 315 | 20.6 | 8.22 | 5.37 | 0.43 | 35.4 |

- About 9 % of submissions start while a suspend point is being passed; they take about 0.58 ms each against 0.008 ms for the
  others, and are 88 % of the time in `sceAgcDriverSubmitDcb`. The cost does not come from memory or residency (the winsys
  keeps every buffer resident and passes no list).
- Kicking only an idle GPU halves the render thread's replay at 4K, but the GPU then works less well (GPU busy +0.3-0.6 ms a
  frame) and pacing at 60 Hz is worse, with either rescue delay. `always` stays the default; `idle` is the candidate for
  120 Hz, where the render thread is the limit, and waits for a TV that takes 120 Hz.

## 2026-11-25: the lifted code's float helpers, measured on the PS5's compile

A Mac profile of the walk (`sample`, 3 minutes in the world) put 28 % of the game's job workers' busy time in one lifted function
(its culling loop) and 72 % in the top 20. A Mac profile ranks functions but cannot show x86 costs, so each change was measured
on the PS5's own compile: the hot functions built for `x86_64-sie-ps5 -march=znver2 -O1` and their code run through `llvm-mca
-mcpu=znver2` (Zen 2 cycles for one pass through the loop's or function's blocks that make no call; lower is better).

| function (share of busy time) | before | inline `v_f3v` add/sub/mul | split `fp_fma32` |
|---|---:|---:|---:|
| A, the culling loop (28 %) | 58.2 | 66.2 | 51.2 |
| function B (7 %) | 80.2 | 91.1 | 70.2 |
| function C (6 %) | 132.1 | 157.1 | 99.1 |
| function D (5 %) | 9.5 | 9.7 | 10.2 |
| function E (4 %) | 1379 | 1418 | 568 |
| function F (3 %) | 86.6 | 97.1 | 87.1 |
| function G (3 %) | 66.7 | 86.2 | 66.7 |
| function H (2 %) | 325 | 331 | 246 |
| function I (1 %) | 255 | 255 | 224 |

- **Inlining `v_f3v`'s add, subtract and multiply was rejected.** On x86 the helper was already inlined in these functions
  (their only calls go to the NaN paths); the NaN test it added made every hot loop bigger and slower. Its two console runs
  (12 and 0 missed refreshes against 44-183) were run-to-run luck, not the change.
- **Kept: `fp_fma32`/`fp_fma64` split** into an always-inlined fused step (where the host has the instruction: `__FMA__` or
  AArch64) and an out-of-line, cold NaN path. Inline, the NaN rules made every fused step big; out of line, the loops around
  it compile 12-59 % smaller in cycles. Bit-identical: `tools/android/fp-difftest` built for the Mac, 0 mismatches against the
  hardware over 400,000 inputs a helper.

## 2026-11-25: NEON float ops as one host vector op (kept)

A prototype on the culling loop (hand-transformed, 0 mismatches in 1.7 million randomised runs) found the loop's cost in the
float helpers, not where the vector registers live: clang -O1 does not unroll `v_f3v`'s lane loop, so every NEON float op went
through a stack temporary lane by lane (corrected llvm-mca, lane loops counted at their trip count: 109 Zen 2 cycles a pass).
`recomp/include/nxrecomp/neon.h` now does each three-same / by-element op as one host vector op and runs the exact path out of
line only when an active lane is NaN: 38 cycles a pass, about a third less static cost across the job workers' top functions.
Bit-identical: 0 mismatches in 350,912,520 comparisons on arm64, x86-64 Zen 2 and baseline x86-64, and against hardware NEON.

Console, 4K walk, 600 s each, A-B-A-B (A: the build with the two changes above, B: the same plus this):

| run | missed refreshes | p99 ms | worst frame ms | game threads' CPU ms/s |
|---|---:|---:|---:|---:|
| A1 | 59 | 19.1 | 26.3 | 2683 |
| B1 | 0 | 18.3 | 25.4 | 2261 |
| A2 | 75 | 19.0 | 24.9 | 2660 |
| B2 | 0 | 18.5 | 22.4 | 2275 |

The game threads take about 15 % less CPU (both pairs, three times the run-to-run spread) and no refresh was missed in either
run. The fused-multiply-add split and the context caches (sections above) showed no difference on their own (144/48 against
75/65 missed, CPU within the spread); they are kept as smaller code. Keeping the vector registers in locals is the next
section.

## 2026-11-26: vector registers in locals (kept, the PS5 build)

The lifter can keep the 32 NEON registers in C locals as it keeps the X registers (`recomp/nxrecomp/locals.py` with
`locals_vec.py`, `GameConfig.vec_locals`), synced with the Ctx at the same calls, returns and runtime escapes. A form it does not
know keeps that function's vector registers in the Ctx. `tools/ps5/build_game.py` lifts with it on; the game config's default
stays off, so PC builds are unchanged (measured on the PS5 only).

Checked before the console:
- **Off is unchanged:** `--vec-locals off` lifts byte-identical files to the lifter before it.
- **Function by function:** 374 functions (the hot ones, every helper form, calls inside loops, 230 at random) run on random
  state and memory in both forms, 1.8 million runs on arm64 and on x86-64 Zen 2 under Rosetta, plus mutation tests (missing
  spills, reloads and stores are caught) and a compiler pass that fails the build on a local read before it is set.
- **Rosetta's own mismatch:** one function differed on x86 under Rosetta only. A test title built from the same harness ran it
  on the console, with the PS5's compile and with the exact Mac x86 code that failed: 0 mismatches in 12,000 runs, against 24 in
  6,000 under Rosetta on the same inputs. Rosetta mis-ran it; an x86 mismatch seen under Rosetta needs a console run before it
  counts.
- **A self-checking build:** every sync compares each vector local the lifter takes to equal the Ctx with it. The Mac walk ran
  its 330 s with 13.4 billion checks over 3,733 functions and no difference.
- **An independent review** found a store before a join that could write a stale local at a landing pad (lean mode; no
  function of this game had it), a lane write ahead of an escape (no such form is lifted), and 296 functions that lost their X
  locals too. All three are fixed; a fuzzer of random control flow found the first in 6 of 3,600 cases before the fix and in
  none after. The 296 functions are now the off form's text, and every other function is byte-identical to the build measured
  below.

Static cost (llvm-mca Zen 2, functions with vector locals): 2-15 % less in 13 of 14 shards sampled, 0.8 % more in one of
rarely run functions; the culling loop 38 -> 28 cycles a pass, one hot loop 17 -> 20.

Console, 4K walk, 600 s each, A-B-A-B (A: the build of the previous section, B: the same plus vector locals):

| run | missed refreshes | p99 ms | worst frame ms | game threads' CPU ms/s |
|---|---:|---:|---:|---:|
| A1 | 0 | 18.4 | 25.2 | 2250 |
| B1 | 0 | 18.4 | 23.9 | 2196 |
| A2 | 0 | 18.4 | 22.3 | 2236 |
| B2 | 0 | 18.4 | 20.1 | 2170 |

The game threads take 2.7 % less CPU (both pairs); pacing is the same. The image grows by 7.8 MiB of code, so flexible memory
on entry to `main` was 350 of 640 MiB against 357 for the build before.
