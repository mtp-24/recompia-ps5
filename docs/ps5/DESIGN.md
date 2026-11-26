# The PS5 port: design notes

Why the PS5 title is built the way it is: what a title sees on the console, how the game's memory fits, the rules for console
runs, and why the title's defaults are what they are. The gate decisions and their evidence are in [`GATES.md`](GATES.md); the
player's guide is [`PLAYERS.md`](PLAYERS.md); the tools are described in [`tools/ps5/README.md`](../../tools/ps5/README.md).

The milestone names (M0, M1, M1.5, M2a, M2b, M3, M4, M5) are used in the code and in `GATES.md`:

| Milestone | What it showed |
|---|---|
| M0 | RADV presents on the console through `VK_KHR_display` and draws (the test title, `tools/ps5/title/smoke_main.c`) |
| M1, M1b | the game's memory, measured on a Mac with Recompia's census gauges (section 2.6) |
| M1.5, M1.5b | Recompia's memory pattern, lazy backing and the write watch, measured on the console by probe titles |
| M2a | the runtime on the console without the game (`runtime/apps/ps5_scene.cpp`) |
| M2b | the game lifted at the PS5 guest base and linked into `eboot.bin` |
| M3 | the game boots to its title screen on the console |
| M4 | 60 minutes of unattended play on the console |
| M5 | performance on the console, and the title's own defaults (section 5) |

## 1. What a title sees on the console

The title is a plain folder, `/data/homebrew/PPSA99742/`, registered on the home screen. Inside its sandbox:

- **`/app0` is the title's own folder** (the registered folder, through nullfs). The title can read and write it: the folder probe
  (`tools/ps5/title/paths_main.c`) wrote, read back, renamed and deleted a file, and made and removed a folder there.
- **`/download0` is writable too**, but small: it was formatted at 321 MiB. statfs reports 16,384 MiB free for both `/app0` and
  `/download0`, which is not their real size.
- **There is no `/data` and no `/temp0`** in a title's sandbox. A path under `/data` gives ENOENT, so nothing can be read from or
  written to the rest of the console's storage, and logs cannot go there.
- **The sandbox may refuse `chdir`**, as it refuses `access()` and `realpath()`, and libc's `getcwd` faults for a title. The runtime
  keeps the working directory itself and resolves relative paths against it (`runtime/src/os/os_ps5_paths.cpp`).
- **Logs go to the kernel log.** The runtime's stderr goes to klog through the platform layer's capture; the test titles write
  each line straight to klog with `sceKernelDebugOutText`, because the capture's reader thread loses the lines still in its pipe
  when a title crashes. klog takes about 25 KB/s, and a writer blocked on the full 64 KiB pipe only wakes when the reader has
  emptied it: a burst of lines held the logging thread 2.7 s (the game thread, the first time the PC's shop list was built). So the
  runtime's log queues its stderr lines (up to 2 MiB) for a thread of its own (`runtime/src/diag/log_stderr_queue.cpp`), and the
  title's end waits up to 3 s for that queue.
- **The exit** is `sceSystemServiceLoadExec("exit")`, as Pit Stop's titles do. The kernel log then shows `Exit spawn failed` and
  `CRASH KILL_END` after a normal end: the shell failing to start a program called `exit`. Saves must be flushed before it.

So everything the game reads or writes is inside the title folder. Its layout (`game-build/ps5/pkp-play.ini`, which ships as
`/app0/pkp.ini`; the paths are relative to `/app0`):

| Path | What | Written by the title |
|---|---|---|
| `eboot.bin`, `sce_sys/`, `sce_module/`, `LEGAL.txt`, `licenses/` | the linked title | no |
| `game.nup` | the dump's ExeFS and RomFS in one stored (uncompressed) package, read in place: `[fs] exefs` and `[fs] romfs` both name it (`tools/ps5/make_nup.py`) | no |
| `shader_cache/spirv/results.tsv`, `shader_cache/spirv.archive/*.pack` | the whole translated shader corpus as a read-only archive (`[nvn] shader_cache`; `tools/ps5/pack_shaders.py`). Nothing is translated on the console: a shader missing from the archive is missing | no |
| `assets/prompts/` | the button icon pack (`prompt_icons.pak`, Kenney's Input Prompts, CC0, with its README and licence): the prompts show the DualSense's buttons (`runtime/src/gfx/play/prompts.cpp`) | no |
| `pipeline/pipeline_cache.bin` | the Vulkan pipeline cache (`[nvn] pipeline_cache`) | yes |
| `save/` | the game's saves (`[fs] save_dir`), a folder for each console user (`save/<user id>/`; `save/no-user/` when the user cannot be read), and `save/adopting` while the saves of earlier builds move to one user (`runtime/src/services/fs_adopt.cpp`) | yes |
| `save/<user id>-archive/` | saves moved aside by **Start a new game** and **Restore a save** (`runtime/src/services/fs_archive.cpp`); `save-archive/` before saves were per user | yes |
| `pkp.ini`, `controls.ini` | the title's settings; `controls.ini` holds only what the player changed | both: `controls.ini` (play settings) and `pkp.ini` (the `[pkp]` rows of the Settings screen: the gameplay mods, `runtime/games/pkp/core/pkp_settings.cpp`) |
| `radv-shader-cache/` | the Vulkan driver's shader cache, at most 8 parts (`runtime/src/gfx/platform_ps5.cpp`; section 5.1) | yes |
| `eboot_crash.txt`, `eboot_freeze.txt` | a crash or memory-floor report and a freeze report, written beside the eboot when one happens (`runtime/src/diag/crash.cpp`, `watchdog.cpp`, `memguard.cpp`) | yes |
| `soak.jsonl` | the play profile's diagnostics: every gauge every 10 s (`[diag] soak_csv`) | yes |
| `prof_samples.folded` | the sampling profiler's stacks, only when `[prof] sample_hz` is set (off in every profile): frames are offsets into the eboot's code and libkernel addresses, named afterwards with the link's unstripped `pie.elf` (`tools/ps5/sample_report.py`). A sampled thread is stopped with a real-time signal (`SIGRTMIN + 6`, sent with `pthread_kill`) whose handler parks it while its registers are read (`runtime/src/os/os_posix_suspend.cpp`); only the guest threads are stopped, and only while `sample_hz` (or `trace` with `stall_ms`) is set: a signal ends a kevent wait with EINTR, and the platform layer's and the Vulkan driver's waits (the render threads', a guest thread's `nvnSyncWait`) are not known to retry, so the other threads show no host stack, and with neither set no thread is ever signalled (the freeze watchdog then reports guest registers only) | yes |

The package is about 7.3 GB (the update's ExeFS and RomFS, 41 files), the shader archive about 6 GB (99,012 shaders; SPIR-V
compresses about 3.9x), the eboot about 0.28 GB: about 13.6 GB in the title folder.

## 2. The console's memory

| | Size | Notes |
|---|---|---|
| Direct memory | 12,096 MiB in all, 11,933 MiB (11.65 GiB) free after RADV starts | measured with flexible memory at 640 MiB. Pit Stop's 11,712 MiB was at 1,024 MiB of flexible memory |
| Flexible memory | 640 MiB (`sce_sys/param.json`, `tools/ps5/build_titles.py` `FLEXIBLE_MIB`) | the eboot's loaded image is flexible memory: the game's eboot (291 MiB loaded) leaves 350 of 640 MiB free on entry to `main`, as measured |
| CPU page-table units | 16,384 | one per touched 2 MiB, whether the 2 MiB is fully backed or holds one 64 KiB unit; an 8 GiB section in 64 KiB units takes 512 units a GiB |
| GPU page-table units | 16,384 | a GPU read of reserved but unmapped address space kills the title, so GPU-imported ranges are backed in full |

Every title logs `[nxrt] start: flexible F of 640 MiB free; direct D of 12096 MiB free` on entry to `main`
(`runtime/src/os/os_ps5_title.cpp`). Flexible memory moves with the size of the image and direct memory does not. Because only
about 350 MiB of flexible memory is left for the game, nothing that grows lives there: the platform layer's `malloc` is direct
memory, and so is every large buffer and cache.

### 2.1 Lazy backing

The game's heap is one section of guest memory, and the game's graphics pools live inside it. With lazy backing (`[memory] backing
= lazy`, the PS5 default, `runtime/src/os/os_ps5_lazy.cpp`) the heap is reserved, and a 64 KiB unit is backed only when the game
first touches it: the access faults, the SIGSEGV handler allocates and maps one unit, and the access retries.

- **Why.** The game commits its whole heap from boot (7.86 GiB of an 8 GiB heap on the Mac) but touches much less of it: at most
  4.86 GiB in the Mac measurements (section 2.6). At a 4K output the game's graphics pools grow by 928 MiB
  (`runtime/games/pkp/render/pkp_gfx_heap.cpp`), so 4K needs a 12 GiB heap, and eager backing cannot back a 12 GiB heap out of
  12,096 MiB of direct memory. At the M3 title screen with an 8 GiB heap, eager backing left 1,553 MiB of direct memory free and
  lazy backing 5,061 MiB.
- **Cost per fault.** Median 8.4 us (p99 11.3): 5.4 us to deliver the signal and return, 2.9 us to allocate and map. 16,384 faults
  backed 1 GiB with no slowdown.
- **System calls.** The kernel answers EFAULT, instead of faulting, when a system call copies into or out of an unbacked page, or
  into a backed page armed read-only (`read` and `write` on a pipe or file, `clock_gettime`). So the runtime backs, and unprotects,
  every guest page a system call writes before making the call.
- **What must still be backed in full:** ranges imported into the GPU (the graphics pools, about 42 chunks and 3.3 GiB).

### 2.2 The 12 GiB budget and the memory guard

The game's settings (`[memory]` in `game-build/ps5/pkp-play.ini`): `app_memory_mb = 12288`, `heap_gb = 12`, `backing = lazy`. In the
4K benchmark the lowest free direct memory was 2,574 MiB (2,301 MiB with FSR 1), and it levelled off after 3 minutes (2,576 MiB free
at 195 s, 2,574 at 695 s). A 1080p play session with an 8 GiB budget bottomed at 3,610 MiB.

The memory guard ends the run cleanly before a pool runs out (`runtime/src/os/os_ps5_vm.cpp` `nxos_host_pools`), and a census line
goes to the kernel log every 5 s. Its floors:

| Pool | Floor | Lowest seen at 4K (of the total) |
|---|---:|---:|
| Direct memory | 600 MiB | 2,301 of 12,096 MiB |
| Flexible memory | 64 MiB | 365 of 640 MiB |
| CPU page-table units | a fifth: 3,276 | 9,235 of 16,384 |
| GPU page-table units | a fifth: 3,276 | 14,250 of 16,384 |

The 8 GiB profiles (`lazy-test`, `walk`, `bench`, the 1080p benchmarks) use the Switch 2 application budget the Mac
measurements used: `app_memory_mb = 8192`, `heap_gb = 8`.

### 2.3 Host stacks

- **The main thread.** The console gives a title's main thread 2 MiB, and it cannot grow. The guest's main thread runs on the host
  thread `main()` runs on, and lifted code nests deeply: the desktop builds give that thread 128 MiB. So every runtime title links
  with `--wrap=main`, and `__wrap_main` (`runtime/src/os/os_ps5_title.cpp`) runs `main()` on a thread with a 32 MiB stack of direct
  memory, backed up front, with 1 MiB of reserved, unmapped address space below it as the guard. 32 MiB is provisional: the Mac
  measured 2 MiB touched over every host stack of a 77-minute session, and 32 MiB is sixteen times that.
- **Other threads.** The platform layer's `pthread_create` gives each thread a 2 MiB direct-memory stack and keeps the stacks in a
  pool: 160 MiB was still held after 32 threads were joined. The desktop default of 64 MiB a thread would reserve 4.6 GiB for the
  game's 69 guest threads, of which the Mac saw about 2 MiB touched.
- **No spinning.** In a probe, 32 threads spinning without yielding starved the main thread and the klog reader for minutes. The
  runtime's threads must not spin.

### 2.4 The write watch

The runtime tracks guest writes with page protections. On the console a 16 KiB `mprotect` costs a median 28.7 us (p99 44.6) on its
own, 39.6 us with 8 busy threads and 50.4 us with 32; a write fault on a watched page costs 34.8 us (5.8 us of it is delivering the
signal, the rest the `mprotect` that releases the page). At the rate the Mac measured (2 protection calls and 1 write fault a frame)
that is 0.07 ms a frame: the write watch is not a frame-time concern.

### 2.5 Translation costs

The PS5 has more of everything than the Switch 2; memory is the tight part because translation adds costs the Switch 2 does not
pay: the converted textures on the GPU beside the game's own copies, a larger eboot (the game's 63 MiB of ARM code becomes a
267 MiB x86 eboot, 291 MiB loaded), RADV and its allocator, the pipeline cache and host thread stacks. The game ships no ASTC
textures (section 2.6), so on the PS5 a texture costs what it costs on the Switch 2: nothing is transcoded.

### 2.6 What the Mac measured (M1, M1b)

Before any console work the game's memory was measured on an Apple silicon Mac with the macOS build of Recompia, 16 KiB pages as on
the PS5, 1080p render targets and an 8 GiB application budget, with census gauges (`census.*`, `runtime/src/mem/census.cpp`) sampled
every 10 s and summed by `tools/ps5/m1_census.py`:

- **M1** (77 minutes in the opening area): the measured sum (guest pages touched outside the graphics pools, the imported pools,
  textures and render targets) peaked at 5.22 GiB; with everything else the census sees, 5.88 GiB. The macOS footprint peaked at
  6.83 GiB. It grew in steps as new content loaded and was flat for the last 35 minutes. M1's kill line for that sum was about
  9.5 GiB, which left room for RADV, the eboot and growth; `GATES.md` then judged the wider sum plus overheads against a line of
  8.5-9.0 GiB.
- **M1b** (87 minutes, the start area and the open Withered Wasteland): 6.06 GiB (6.11 GiB counted in 64 KiB units).
- **Estimated PS5 total**, adding the runtime's own memory (about 0.9 GiB on the Mac) and the eboot: about 7.1-7.25 GiB with lazy
  backing, about 10.2-10.25 GiB with eager backing, against 11.65 GiB free.
- **Textures:** a static scan of the RomFS (`tools/ps5/romfs_textures.py`) found 14,713 textures, 5.86 GiB stored, 93.4 % of the
  bytes BC1-BC7 and the rest small uncompressed formats; no ASTC. At run time the game initialised 5,028 BC textures and no ASTC.
- **Write tracking:** 1.8-2.0 protection calls and 0.9-1.0 write faults a frame.
- **Shaders:** 6,070 distinct shaders used in the opening area, none missing from the full corpus.
- **Not measured:** an island-scale state (a built-up island after hours of play). The game's fixed heap bounds the guest side; the
  host's texture images are the one term it does not bound. Lazy backing, the low-memory notice and the memory guard are the
  protection until it is measured (`GATES.md`, condition 2).

## 3. Rules for console runs

For anyone developing on a console with these tools. A kernel crash or a damaged file system costs a reboot and running the
jailbreak again by hand.

1. **Never use more than 80 % of a console resource.** Memory and page-table probes stop at 80 % of the direct memory and the
   page-table units available and never exhaust either on purpose (`tools/ps5/title/probe_main.c` `CAP_PERCENT`); the runtime's
   memory guard keeps a fifth of each page-table pool (section 2.2).
2. **Write only to the title's folder** (`/data/homebrew/PPSA99742/`) and, from inside the title, its own `/download0`. Never touch
   `/system*`, `/preinst` or `/user/app`.
3. **Free space.** Check the console's `/data` before a copy, and stop if fewer than 20 GB would remain. The build stops when
   its disk would have less than 15 GB free (`tools/ps5/build_game.py` `DISK_FLOOR`).
4. **Check every copy** against `SHA256SUMS`, and do not copy while one of these titles runs.
5. **Watch the kernel log for the whole run.** A panic, a page-table warning, a GPU fault or a console that stops answering means:
   stop, do not retry.
6. **No GPU work known to hang the GPU** (mesh and task shaders).
7. **The only payload these tools send to an ELF loader is `titlectl`** (`tools/ps5/titlectl.c`), built from source here, which
   starts, stops and reports one title only.
8. **A change to `sce_sys/param.json` needs the title registered again.** The console reads it when the title is registered, not
   when it starts: copy the whole folder and register it again; replacing files under a registered title is not enough. Every
   title built here carries the test title's `sce_sys/` (`tools/ps5/deploy_game.py` compares them), so the test titles and the
   game are rebuilt together when it changes.
9. **One title ID for everything: `PPSA99742`** (`tools/ps5/build_titles.py` `TITLE_ID`). The test titles and the game share it,
   so going from one to another replaces `eboot.bin` only. It is not Pit Stop's (`PPSA99192`, `PPSA99193`); check that it is not
   already in `/user/app` or `/data/homebrew` on a console before the first install.

## 4. The display

- **Output:** `[gfx] output_mode = auto`, the largest mode the console offers (3840x2160; the console scales it to what the TV
  takes), at 59.94 Hz (or 119.88, below).
- **HDR10** where the TV and the console's HDR setting take it. The title declares HDR in `param.json` (attribute 0x20000000), the
  system then keeps sending HDR to a TV that takes it, and `[hdr] mode` keeps the game's auto, which follows what the display
  surface offers (`runtime/src/gfx/platform_ps5.cpp` `window_hdr`). The system's calibration gives the peak (981 nits on the TV it
  was measured on). On an SDR TV the output stays SDR.
- **120 Hz is optional:** Settings > Display > Refresh Rate (`controls.ini` `[display] refresh_rate = 120`), from the next start.
  The title declares it may ask for 119.88 Hz (`param.json` attribute3 0x40); the runtime asks only at 120
  (`runtime/src/gfx/platform_ps5.cpp`, `platform::InitOptions::refresh_hz`), and keeps 119.88 Hz where the TV takes it at the present
  output, else 59.94 Hz. The row is the console's alone (`runtime/src/host_profile.cpp`: `refresh_choice`). What 120 needs follows the
  refresh the display took, with no other key: `[upscale] scene_auto_fps` unset aims the scene's resolution at it (120 fps), and
  `[nvn] submit_thread` auto turns the submit worker on at it (`submit_thread_hz`; section 5.1).

## 5. Why the defaults are what they are (M5)

M5 measured the game on the console with the same 10-minute walk every time: a save in the Withered Wasteland, the runtime's
scripted input (`tools/ps5/walk_script.py`, same seed), 600 s in 10 s windows starting 60 s after the title screen (`[bench]`,
`runtime/src/diag/bench.cpp`).

### 5.1 The decisions

The title's factory play settings (`runtime/src/host_profile.cpp`; `controls.ini` names none of them) and its game settings
(`game-build/ps5/pkp-play.ini`):

| Setting | Value | Why |
|---|---|---|
| Output | 4K (`[gfx] output_mode = auto`) | at 3840x2160 with the scene at full size the GPU was busy 8.0 ms of the 16.7, and the walk held 59.8 fps |
| Frame rate | a locked 60: `fps_limit = 0`, `vsync = 1` | the 60 Hz display and the game pace it; every run held 59.5-59.9 fps |
| Scene resolution | `[upscale] scene_auto = 1`, 50-100 % (`scene_auto_min = 50`, `scene_auto_busy = 0.9`, `scene_auto_render = 0.9`) | the 3D scene's resolution follows the GPU and the render thread; menus and the HUD stay at the output's size (below) |
| Picture | `quality_preset = switch2` with `anisotropy = 4` | the Switch 2 picture; 4x anisotropic filtering cost nothing measurable (bench4k-aniso: 59.9 fps, 42 missed refreshes) |
| HDR | the game's auto: HDR10 where the TV takes it | the HDR output pass costs about 0.02 ms of GPU a frame (section 5.3) |
| FSR 1 | off; the title has no Upscaler row (fixed tuning) | it costs 1.1 ms of GPU at 4K, over the 0.5 ms an always-on extra may cost |
| Memory | 12 GiB budget and heap, lazy backing | section 2.2 |
| Buttons | `[pad] label_abxy = 1` | cross is the game's A |

**The render thread counts.** At 4K the render thread's submission grows from 1.66 ms to 6.80 ms a frame with the same number and
size of submissions: the cost is in the console's submission call and tracks the size of the targets, not what is drawn into them.
At a 4K output a 50 % scene took 2.2 ms less render replay a frame than 100 % (9.78 against 11.95 ms). So `scene_auto` lowers the
scene while the render thread is busy 90 % of the time and frames run late, as it does for a busy GPU (`scene_auto_render`,
`runtime/src/gfx/extras/scene_auto.cpp`). With the High picture at 4K that held 59.7 fps with 159 missed refreshes and the scene at
85-95 % (median 90 %), against 59.0 fps and 580 missed at a fixed 4K.

**The runtime's locks.** The kernel lock and the condition variables the runtime waits on were a pthread mutex and condition
variable on the console, and every contended hand-off put the waiting thread to sleep in the kernel. They are now two words
each (SRWLOCK and CONDITION_VARIABLE, `runtime/src/os/os_posix_sync.cpp`): a lock that spins briefly before it sleeps on its
word, and a condition variable whose waiters sleep on a sequence word and whose wake makes no system call when none waits. On
the 120 Hz walk, with `[kernel] sync_wait = cv` as before: free play 64.1 -> 87.8 fps, 1 % low 53.4 -> 72.3, median frame
15.5 -> 11.35 ms, and the world reached in 34.4 s instead of 38.6 s.

**Open files.** A title on the console holds at most 265 descriptors (measured by opening until EMFILE; RLIMIT_NOFILE reports
13952). The game and the runtime keep about 85 open in play. RADV's disk shader cache (`/app0/radv-shader-cache`, Mesa's database
form) is split into 50 parts by default and keeps each part it has opened open, its `.db` and `.idx` each opened twice: 4
descriptors a part (measured). The first compile of new pipelines (the PC's first event) took the process from 92 to 264
descriptors, and the next save failed with EMFILE, which ends the game. The title asks for 8 parts of 64 MiB
(`MESA_DISK_CACHE_DATABASE_NUM_PARTS = 8`, `MESA_SHADER_CACHE_MAX_SIZE = 512M`, `runtime/src/gfx/platform_ps5.cpp`): Mesa fills
the parts in turn and makes one only when the ones before are full, so the pipelines' cache holds at most 32 descriptors, and the
built-in shaders' own 32 MiB cache a part or two. A part gets the size limit divided by the parts, and a write into a full one
compacts it on Mesa's cache thread, which a lookup in that part waits for: 64 MiB parts keep that to at most 32 MiB of rewrite (one part of the default 1 GiB could
rewrite half a GiB). A cache written with 50 parts keeps parts 0 to 7 and leaves the others on disk unused; the pipelines in those are
compiled once more where they are first needed. Only RADV's own cache changes: the runtime's `pipeline_cache.bin` and the translated shader archive do not (no
shader rebuild, PROJECT.md 6.5).

**Rejected or parked:**

- `[nvn] present_ahead = 2`: missed refreshes went up to 243 (from 99).
- `[nvn] compute_shadows = 0`: applied, but the gain was not measurable (6.57 against 6.63 ms of render replay).
- **Mapping the game's thread priorities** to the console's (`scePthreadSetprio`): pacing got worse, 261 missed refreshes against
  99 at 1080p and 223 against 73 at 4K. On the PS5 the game's thread priorities and core masks are dropped, as on other POSIX hosts.
- **A core of their own for the runtime's background threads** (texture preparation, pipelines, prewarm; the game's threads and
  the render thread on the other 11 of the title's 13 CPUs): over two A-B pairs the missed refreshes were 83 and 127 against 183
  and 67, inside the run-to-run noise, and the worst frame grew (44-50 ms against 29-36 ms: background work waits behind one core).
  A title thread may run on CPUs 0-12 of the 16.
- `[nvn] submit_thread` on: render replay fell from 12.1 to 5.0 ms, but 342 refreshes were missed against 211. It stays off at 60;
  at the 120 Hz output, whose 8.3 ms frame has no room for a 12 ms replay, auto turns it on (section 4).

**Missed refreshes** (42-243 in 600 s, depending on the run) are mostly run-to-run noise. Within a run, the windows with the most
draws miss the most: the game's own frame runs long while its main thread waits for its job threads (culling, LOD, draw building),
not the render thread.

### 5.2 The console runs (60 fps, vsync, no frame limit)

| Run | Settings | fps | Refreshes missed | GPU busy ms | Render replay ms (submit) | Lowest free direct memory |
|---|---|---:|---:|---:|---:|---:|
| bench60 | 1080p, the game's own targets | 59.8 | 99 | 2.62 | 6.63 (1.66) | 4,086 MiB |
| bench60, `present_ahead = 2` | | 59.5 | 243 | | 6.47 (1.70) | |
| bench60, `compute_shadows = 0` | | 59.6 | 208 | | 6.57 (1.67) | |
| bench60-high | High picture (anisotropy 8, LOD bias -0.5, high shadows, SMAA high) | 59.8 | 94 | 3.87 | 7.66 (2.57) | |
| bench4k | 3840x2160 output, `scene_auto` (held at 100 %) | 59.8 | 102 | 7.99 | 11.95 (6.80) | 2,574 MiB |
| bench4k-fixed | 4K output, scene held at 50 % (1080p) | 59.7 | 171 | 5.95 | 9.78 (4.75) | 2,561 MiB |
| bench4k-aniso | as fixed, 4x anisotropic filtering | 59.9 | 42 | 5.90 | 9.84 (4.65) | 2,514 MiB |
| bench4k-fsr1 | as fixed, FSR 1 to the output | 59.8 | 106 | 7.07 | 10.93 (5.80) | 2,301 MiB |

### 5.3 The HDR output's cost (same eboot, A-B-A-B)

| Run | Output | fps | Refreshes missed | GPU busy ms | Present pass GPU ms |
|---|---|---:|---:|---:|---:|
| A1 | HDR10 | 59.7 | 129 | 8.11 | 0.302 |
| B1 | SDR | 59.7 | 115 | 8.04 | 0.282 |
| A2 | HDR10 | 59.6 | 200 | 8.22 | 0.306 |
| B2 | SDR | 59.7 | 141 | 8.07 | 0.281 |

The HDR output pass costs about 0.02 ms of GPU a frame. The gap in missed refreshes (mean 165 against 128) is smaller than the gap
between the two HDR runs (71): run-to-run noise.

### 5.4 The profiles

`tools/ps5/deploy_game.py --profile NAME` picks the title's `pkp.ini` and `controls.ini` from `game-build/ps5/`:

| Profile | Settings | What it is for |
|---|---|---|
| `play` | `pkp-play.ini`, `controls.ini` (the factory values) | what players get (`tools/ps5/make_title.py`) |
| `play120` | `play` with `controls-120.ini` (`[display] refresh_rate = 120`) | the optional 120 Hz mode (section 4) |
| `boot` | `pkp.ini`, `controls.ini` | a first boot: the run ends 20 s after the game's first prompt |
| `lazy-test`, `walk`, `bench` | 8 GiB budget, `controls-30.ini`: 30 fps without vsync, the console's render size, the game's own texture filtering | the values M4 was measured with: 60 minutes of play at a frame time p50 of 33.3 ms in every window, p99 above 40 ms in 3 of 363 windows |
| `bench60`, `bench60-high` | 8 GiB budget, `controls-60.ini` (1080p, uncapped with vsync) or `controls-60-high.ini` (the High picture) | the 1080p rows of section 5.2 |
| `bench4k`, `bench4k-fixed`, `bench4k-high` | `pkp-bench4k.ini` with the factory values, the scene held at 50 %, or the High picture | the 4K rows of section 5.2, and the render-thread signal (4K with high shadows took 16.2 ms of render replay a frame) |
| `bench60-pan`, `bench60-pan-lod`, `bench4k-pan` | the camera-pan stress run (`tools/ps5/pan_script.py`): the camera turns slowly at the horizon from high ground, 14 times; `-lod` adds `[pkp] lod_distance = 0.5` | frames dropped while the camera goes round; `tools/ps5/bench_marks.py` reads the cold turn against the warm ones |
| `bench4k-submit` | `bench4k` with `[nvn] submit_thread` on | section 5.1 |
| `bench4k-hdr`, `bench4k-sdr` | `bench4k` with HDR as the factory gives it, or off | section 5.3 |
