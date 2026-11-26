# tools/ps5: the PS5 toolchain and the gate titles

Builds PS5 titles on a Mac (arm64) or on Linux (x86-64 or arm64; Windows through WSL2), without a PS5 SDK, the way Mario
Kart World: Pit Stop's player builder does: `zig` as the linker (and as `zig cc -target x86_64-freebsd` for generated C),
LLVM clang with the `x86_64-sie-ps5` target for the platform code, a bundle of link inputs, and `ps5-native-tool` to
convert and fake-sign `eboot.bin`. The hosts are the ones `setup_toolchain.py` `PINS` has a zig for; the tools each host
needs are in [`docs/ps5/PLAYERS.md`](../../docs/ps5/PLAYERS.md). Design, memory and the rules for console runs:
[`docs/ps5/DESIGN.md`](../../docs/ps5/DESIGN.md); the gate decisions: [`docs/ps5/GATES.md`](../../docs/ps5/GATES.md).

## Use

```sh
python3 -I tools/ps5/setup_toolchain.py     # downloads (SHA-256 pinned), builds and assembles the bundle
python3 -I tools/ps5/build_titles.py        # builds the M0, M1.5, M1.5b and M3 path-probe titles and titlectl
python3 -I tools/ps5/build_runtime.py --deps DIR   # builds the runtime for the PS5 and links the M2a title
```

Needs an LLVM clang that knows `x86_64-sie-ps5` (Homebrew `llvm`, Linux's `llvm-N`/`clang-N` packages, `clang` on
`PATH`, or `--llvm-bin` / `PS5_LLVM_BIN`), the host's `cc`/`c++`, `tar`, `unzip`, `patch`, `rev`, and `zstd` on Linux; for
RADV also `meson`, `ninja`, `bison`, `flex`, `glslangValidator` and a running `docker` (`setup_toolchain.py` checks them
first; `docs/ps5/PLAYERS.md` lists the packages for each system). Everything goes to `../recompia-ps5-work/toolchain/` beside the repository (or
`--work DIR`, or `RECOMPIA_PS5_TOOLCHAIN`), never into the repository:

| Folder | What |
| --- | --- |
| `dl/<name>/` | each download, checked against its pin |
| `x/<name>/` | each archive unpacked into its own folder |
| `build/` | the SDK with the platform layer, host tools, objects |
| `bundle/` | the link inputs; `PROVENANCE.json` says where each file came from and its SHA-256 |
| `dist/` | the titles, `titlectl.elf` and `SHA256SUMS` |

## What is built here and what is prebuilt

Built from source on this machine: `ps5-native-tool`, `libc.prx` (byte-identical to PS5_Vulkan's recorded digest,
or the setup fails), `app_crt.o`, the `libSceAgc*.so` link stubs, `libps5platform.a`, RADV (below), the titles and
`titlectl`.

Prebuilt, each checked by SHA-256: the payload SDK v0.42 release (crt, libc, libc++/libc++abi/libunwind, the system
library stubs; upstream's binaries, which Pit Stop and PS5_Vulkan titles were validated with, and byte-identical to
the copies in Pit Stop's bundle), LLVM's compiler-rt builtins (from Pit Stop's ps5-0.2.1 Linux builder), and zig 0.17.1.

**RADV** (`lib/libvulkan_radeon.ps5.a`) is built by `build_radv.py`: PS5_Mesa at `0f86253` (the source archive Pit Stop
publishes) with the patches in [`radv/`](radv/) applied in name order. The first five are Pit Stop's (`ps5_mesa-*.patch`,
the set its prebuilt archive was built with: their digest is the `patch sha256` of that archive's `PROVENANCE.txt`);
this project's own follow. It needs `meson`, `ninja`, `bison`, `flex`, `glslangValidator` and a running `docker` (colima on a Mac): the
build machine's `mesa_clc` and `vtn_bindgen2` are built and run in a Linux container (`radv/clc-host.Dockerfile`),
because they need an LLVM with libclc and the SPIR-V translator. RADV itself is built here with the SDK's compiler
wrappers (`radv/ps5-cross.ini`); Mesa's build Python modules are hash-pinned in `radv/requirements.txt`. With Pit
Stop's patches alone it defined the same 8,676 strong symbols as Pit Stop's prebuilt archive and ran the M0 title on the
console as that one did. The archive's inputs, what it was built with (container image and tool versions, Python, the
patched files' digest) and its digest are in `bundle/lib/RADV-PROVENANCE.txt`.

## The titles

All use title ID `PPSA99742` (`build_titles.py` `TITLE_ID`), the same name, icon and `param.json`, so going from one to
another replaces `eboot.bin` only. An application's sandbox does not see `/data` (the M0/M1.5 console run), so their
results go to the kernel log. Only the M3 path probe writes files: in `/app0` and `/download0`, under fixed names it
removes again (docs/ps5/DESIGN.md section 1).

| Title | Source | What it does | Its result line |
| --- | --- | --- | --- |
| `dist/m0-smoke/PPSA99742/` | `title/smoke_main.c` | M0: opens the display through RADV, presents 600 frames (10 s) with a triangle drawn by a vertex and a fragment shader, logs pacing, and checks a draw off-screen (64×64, read back) | `M0 RESULT: PASS ... draw=ok` |
| `dist/m15-probe/PPSA99742/` | `title/probe_main.c` | M1.5: Recompia's memory pattern (8 GiB section at `0x1000000000`, 64 KiB alias views, a RADV host-pointer import of an alias view with GPU fill/copy through it, 16 KiB `mprotect` churn), 640 MiB flexible memory; capped at 80% of the direct memory and page-table units available | `M15 SUMMARY ...`, `M15 RESULT: PASS ...` |
| `dist/m15b-lazy/PPSA99742/` | `title/lazy_main.c` | M1.5b: lazy backing (a 2 GiB reservation backed 64 KiB at a time by a SIGSEGV handler: 16,384 sequential and 512 sparse faults), write faults on read-only pages, what the kernel does with unbacked and read-only pages (pipe and file `read`/`write`, getters), 600 frames with M1's write-watch work (2 protection calls and 1 fault a frame) and the triangle, and last `mprotect` with 0/8/32 busy threads (time-capped); same 80% caps | `M15B SUMMARY ...` (four lines, the first two before the frames), `M15B RESULT: PASS ...` |
| `dist/m2a-scene/PPSA99742/` | `runtime/apps/ps5_scene.cpp` (`build_runtime.py`) | M2a: the Recompia runtime (nxrt, `NXRT_PS5`) without a game: memory backend checks (1 GiB heap section with an alias view, a 4 MiB committed region), the graphics shell's test scene on the TV for 1,200 frames with pad input and audio, a write-tracking fault, everything released; a watchdog closes the title when a phase passes its deadline | `M2A MEM ...`, `M2A SCENE ...`, `M2A RESULT: PASS ...` |
| `dist/m3-paths/PPSA99742/` | `title/paths_main.c` | M3 preparation: which folders a title can write. For `/app0`, `/download0` and `/temp0`, where each exists, it creates, writes (64 KiB), reads back, renames and deletes a probe file and makes and removes a subfolder, all under fixed names it removes again; `/data` is only looked at | `PATH <folder> ...`, `M3PATHS RESULT: writable=...` |

Logs: the kernel log, prefixed `[recompia-ps5 M0]`, `[recompia-ps5 M1.5]`, `[recompia-ps5 M1.5b]`,
`[recompia-ps5 M3paths]`, written line by line with `sceKernelDebugOutText` (not through the platform's stderr pipe,
whose reader thread loses the lines still in the pipe when a title crashes). The M2a title logs through the runtime,
whose stderr goes to the kernel log prefixed `[nxrt]`; its lines start `M2A`.

The exit: every title ends with `sceSystemServiceLoadExec("exit")`, as Pit Stop's does (its bundle's
`catchReturnFromMain` is the same call). The shell then kills the title and fails to start a program called `exit` in
its place, which the kernel log shows as `Exit spawn failed : 0x80aa001a` and `CRASH KILL_END` after a normal process
end (`title/title_common.c` explains the log). The launcher's calls (`sceLncUtil*`) do not bind in these titles:
the import stays at 0 and a call crashes (the ps5-probe2 M0 run). `ps5-native-tool` tags them with the library
`libSceSystemService`, which is most likely not the library the console exports them under, and `ps5_link.py`'s import
check only proves a stub exports the name.

`build_titles.py --churn-rate N` builds the M1.5 probe with M1's measured write-watch arms a frame as a fourth churn
rate. The churn times protection calls only: no write fault is taken, and one thread makes the calls. M1.5b measures the
faults.

`test_probe_host.py` runs both probes on the build machine against a model of the console's memory calls that aborts on
any breach of the probes' safety rules (no GPU there, so M1.5's import is not covered; M1.5b's kernel-copy answers are
the host's).

The triangle's SPIR-V is committed in `title/tri_spirv.h`; `gen_shaders.py` makes it from `title/shaders/` with
`glslangValidator` and checks it with `spirv-val` (`--check` compares without writing).

`titlectl.elf` (`titlectl.c`) is the launcher payload for the ELF loader: one-line commands on port 9032
(`ping`, `status`, `launch`, `kill`, `exit`), for `PPSA99742` only.

## The game title

Made from the player's own dump, all of it outside the repository (`docs/ps5/DESIGN.md` section 1):

```sh
python3 -I tools/ps5/build_game.py --exefs DUMP/exefs ...        # the lift and the link: <work>/dist/m2b-game/PPSA99742/
python3 -I tools/ps5/make_nup.py --exefs ... --romfs ... --out DATA/game.nup --lister ...
python3.14 -I tools/ps5/pack_shaders.py --spirv CACHE --out DATA --checker ...
python3 -I tools/ps5/deploy_game.py --profile play [--data DATA]  # lists the title folder with SHA-256; uploads nothing
```

`build_game.py` lifts with the vector registers in C locals as well (`NX_VEC_LOCALS=on`; `docs/ps5/GATES.md`, 2026-11-26); the
PC builds keep the game config's default, off.

`--spirv` is the launcher's `shader_cache/spirv/` in any of its storage states: loose files, packed (its `spirv.archive/` beside it)
or partly packed; `pack_shaders.py` takes each shader where the runtime would and writes a clean archive of the translated ones.

The title folder is then the linked title, `game.nup`, `shader_cache/`, `assets/prompts/` (the button icon pack), the settings from `game-build/ps5/` (for `--profile
play`: `pkp-play.ini` as `pkp.ini`, and `controls.ini`) and the empty folders `save/` and `pipeline/`. Without `--profile`
the settings are `boot`'s (`pkp.ini`): a first-boot test that ends the run 20 s after the game's first prompt; the other
profiles are listed in `docs/ps5/DESIGN.md` section 5.4. `deploy_game.py` writes `<work>/dist/m3-deploy/manifest.tsv` and
`SHA256SUMS` for copying and checking it. The title's log goes to the kernel log (`pkp.ini` `[log]`), with a line per
start-up stage and a memory census every 5 s (`runtime/docs/CONFIG.md`, `[boot]` and `[memory]`); the play profile also
writes `soak.jsonl` into the title folder (`[diag]` in `pkp-play.ini`), and no screenshots (the benchmark and test profiles
keep theirs in `shots/`).

`[prof] sample_hz` in the title's `pkp.ini` turns the sampling profiler on (`runtime/docs/CONFIG.md`): it writes
`prof_samples.folded` into the title folder. `sample_report.py` names its frames with the unstripped ELF of the same link
(`<work>/build/<name>/link/pie.elf`) and prints, per thread, the leaf functions, the time in waits and in system calls such as
`clock_gettime` with the functions that make them, and the inclusive counts:

```sh
python3 -I tools/ps5/sample_report.py prof_samples.folded --elf <work>/build/m2b-game/link/pie.elf [--thread NAME]
```

For players, `make_title.py` runs all of it in order (the toolchain, the test title, the host tools that check the data, the
game, `game.nup`, the shader archive, the folder) and assembles `<out>/PPSA99742/` with `SHA256SUMS`; a second run goes on
where a failed one stopped. Their guide: [`docs/ps5/PLAYERS.md`](../../docs/ps5/PLAYERS.md).

```sh
python3 -I tools/ps5/make_title.py --exefs DUMP/exefs --romfs DUMP/romfs --spirv CACHE/spirv --out DIR
```

## A release

`release_ps5.py` stages a release in a folder and publishes nothing: this repository's source at the release commit, the
game-free test title (M0), and in `source/` the corresponding source of every part a title links or the toolchain builds
(GPL-3.0 section 6: the PS5_PayloadSDK fork, PS5_Vulkan, PS5_Mesa with Mesa's zlib wrap, zlib, the payload SDK v0.42, the
runtime's third-party archives; each checked against its pin), with `SOURCES.txt` and `SHA256SUMS`. Before anything is kept
it checks every file and every archive member for game data, by name and against byte samples of the dump given with
`--exefs` and `--romfs`; one hit stops it.

```sh
python3 -I tools/ps5/release_ps5.py --exefs DUMP/exefs --romfs DUMP/romfs --out REL
```

Publishing is one step, taken only with the owner's approval and with this repository public (the test title links
GPL-3.0-or-later code, so its source must be as public as the title):

```sh
gh release create ps5-vX.Y.Z --repo mtp-24/recompia-ps5 --title "Recompia PS5 vX.Y.Z" --notes-file NOTES.md \
    REL/*.tar.gz REL/*.zip REL/SHA256SUMS REL/source/*
```

## Licences

See [`licenses/README.md`](licenses/README.md): what is adapted from Pit Stop (MIT, notices kept), and why the built
titles are GPL-3.0-or-later as a whole.
