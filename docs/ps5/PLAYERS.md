# Recompia on a PS5: building and installing the title

This builds a native PS5 homebrew title of the game from **your own dump**, on your own computer, and puts it on your own
jailbroken PS5. Nothing of the game is in this project or in any of its downloads: the title folder you make holds the game's code
and files, so it stays on your computer and your console. **Never share it.**

## What you need

| | |
|---|---|
| The game | your own dump of the game, update 2.0.1a (update 655360): its ExeFS (`main`, `main.npdm`, `sdk`, `subsdk0`, `rtld`) and its complete RomFS (the update over the base game). The ExeFS is checked against the supported build's SHA-256 values and refused otherwise. |
| A computer for the shaders (step 1) | any computer that runs [Recompia](https://github.com/Dittobyte/Recompia/releases/latest), the desktop version of this project: Windows, Linux or macOS. It can be the computer of step 2. About 25 GB free for the translated shaders. |
| A computer for the title (step 2) | a Mac with Apple silicon (macOS 15 or later), a Linux PC (x86-64 or arm64, Ubuntu 26.04 or a distribution as recent), or a Windows PC through WSL2 with Ubuntu 26.04. About 60 GB free. Keep this repository and its work folder on paths without spaces (the RADV build refuses them). |
| Tools on a Mac | [Homebrew](https://brew.sh), then `brew install llvm lld meson ninja cmake glslang molten-vk python@3.13 python@3.14 colima docker`, and `colima start` (again after each restart of the Mac: the RADV build runs two of Mesa's tools in a Linux container, which sees only your home folder, so keep the work folder there). |
| Tools on Linux | `sudo apt install build-essential cmake ninja-build meson python3 python3-venv python3-pip git unzip patch zstd xz-utils bsdextrautils bison flex glslang-tools libx11-dev clang-22 llvm-22 lld-22 docker.io`, then `sudo usermod -aG docker $USER` and log in again (the build starts containers as you, without `sudo`). Another distribution needs the same tools: Python 3.14, meson, CMake, Ninja, clang and LLVM 22 or later (found in `/usr/lib/llvm-N/bin` or on `PATH`; otherwise set `PS5_LLVM_BIN` to the folder with `clang` and `llvm-ar`), bison, flex, glslang, rev, zstd, the X11 development headers (Xlib and xcb) and a running Docker. |
| Tools on Windows | WSL2 with Ubuntu 26.04 (in PowerShell: `wsl --install -d Ubuntu-26.04`; `wsl --list --online` shows the exact name), then the Linux tools above inside Ubuntu. Docker Desktop with its WSL integration turned on for that Ubuntu works in place of `docker.io`. Keep the repository and the work folder in Ubuntu's own home folder (`~`), not under `/mnt/c`: the build is far slower there. |
| A PS5 | a PS5 on a firmware with a homebrew jailbreak and an ELF loader running, with **ps5upload** or an FTP server to copy files, and about 14 GB for the title plus 20 GB left free on its internal storage. |
| A TV | any TV. The title sends 4K at a locked 60, and HDR10 where the TV and the console's HDR setting take it. 120 Hz is optional (below). |

## Step 1: translate the shaders with Recompia (any computer)

The PS5 cannot translate the game's shaders, so the title carries all of them, translated ahead of time by Recompia's own
shader setup. This is the setup anyone who plays Recompia on a computer goes through; if you already play it there, check point 3
and go on to point 4.

1. **Install Recompia** from its [latest release](https://github.com/Dittobyte/Recompia/releases/latest) (Windows, Linux or
   macOS) and give it your dump when it asks.
2. **Press Set up** and let it finish. It builds the game for that computer and translates the shaders it finds in your dump (about
   99,000; it shows its progress).
3. **Press Play once.** The game also builds a few hundred shaders while it runs, which no scan of the dump can find. Before the
   game starts, Play collects and translates them (on Windows Set up has already done it). When the game's title screen shows, you
   can close it.
4. **Find the folder:** `shader_cache/` inside the folder Recompia's Settings shows as **Install folder**. It holds `spirv/`
   (with `results.tsv`) and, when Settings > Shader files says "Packed" or "Partly packed", `spirv.archive/` beside it. Any of
   Recompia's storage choices works. If step 1 ran on another computer, close Recompia and copy the whole `shader_cache/` folder to
   the computer of step 2 (an external drive or a network copy; about 6 GB packed, about 23 GB as loose files). On Windows with
   WSL2, Ubuntu reads the Windows folder directly: `C:\Users\you\...` is `/mnt/c/Users/you/...`.

A shader missing from the cache is a model that does not draw on the PS5, so do not skip point 3.

## Step 2: build the title (Mac, Linux or Windows with WSL2)

From a checkout of this repository (on Windows, in the Ubuntu terminal of WSL2):

```sh
python3 -I tools/ps5/make_title.py --exefs /path/to/dump/exefs --romfs /path/to/dump/romfs \
    --spirv /path/to/shader_cache/spirv --out ~/Recompia-PS5
```

`--spirv` is the `spirv/` folder inside the `shader_cache/` of step 1; a `spirv.archive/` beside it is read too.

It checks the shader cache and your dump first (in seconds), then downloads and builds the PS5 toolchain (pinned by SHA-256),
lifts and compiles the game and packs its data and the shaders; the first run takes about 30 to 60 minutes. A run that stops can
simply be started again: finished steps are kept. The logs are in `recompia-ps5-work/make_title-logs/` beside the repository.

The result is `~/Recompia-PS5/PPSA99742/` (about 13 GB: `eboot.bin`, `game.nup`, `shader_cache/`, `assets/prompts/` (the button icons), the
settings, the licences and `SHA256SUMS`, the checksum of every file in the folder). On the same disk as the work folder the large files are clones (Mac) or
hard links (Linux) and take no extra room; the settings files are always copies, so editing them changes nothing else. On Windows, Explorer shows the folder as `\\wsl$\Ubuntu-26.04\home\<you>\Recompia-PS5`
for the copy to the console.

## Check the console first (optional, 25 MB)

The build also makes a game-free test title in `recompia-ps5-work/toolchain/dist/m0-smoke/PPSA99742/` (a release carries it as
`recompia-ps5-<commit>-test-title.zip`). Copy and register it like the game below, then start it:

- **On the TV:** a colour sweep from blue to teal with a triangle over it, for ten seconds; then the title closes by itself and
  you are back on the home screen. No picture, or a title that closes at once, means the console's graphics do not work for these
  titles.
- **In the kernel log**, if your jailbreak serves it (for example a klog server payload on port 3232: run
  `nc <console address> 3232` on your computer before you start the title): its lines start `[recompia-ps5 M0]`, and the result is
  `M0 RESULT: PASS ...`, or `M0 RESULT: FAIL ...` with the step that failed. The `Exit spawn failed` and `CRASH KILL_END` lines
  after it are the system's normal answer to the title closing itself.

Copy the game over it afterwards: both use the same title ID.

## Copy it to the PS5 and add it to the home screen

**With ps5upload** (recommended): connect to the console, upload the folder `PPSA99742` to `/data/homebrew/PPSA99742`, then use
**Register** on that folder.

**With FTP** (port 2121 on most FTP payloads): upload the folder `PPSA99742` to `/data/homebrew/` with every file in binary mode,
then register the folder with your homebrew installer.

The title appears on the home screen as "Recompia PS5 Test" (title ID PPSA99742), the same name as the test title.

Then check the copy: every file must match `SHA256SUMS` (ps5upload's hash check of the uploaded folder; with FTP, download the
files again and run `shasum -a 256 -c SHA256SUMS` on a Mac, or `sha256sum -c SHA256SUMS` on Linux, in that folder). A file that does not match is copied again. Once you
have played, `controls.ini` holds your settings and no longer matches; that is expected.

## Updates and backups

Your saves and settings live in the title folder, `/data/homebrew/PPSA99742/`:

- `save/`: the game's saves, a folder for each PS5 user (named by the user's id), so every user of the console has their own game.
  The saves of builds before that go to the first user who starts this one before saving a game in it: `save/adopting` names that
  user while they move, nobody else's start touches them, and that user's next start finishes a move that was cut short. A game
  that user saved before the move finished is kept in their save archive. **Never delete it**, and never replace it with the
  empty `save/` of a new build.
- `save/<id>-archive/` (`save-archive/` before saves were per user): saves set aside by **Start a new game** and **Restore a save**.
- `save/no-user/`: the saves of a start whose PS5 user could not be read (the game says so); nobody's own saves.
- `controls.ini` and `pkp.ini`: your settings from the game's Settings screen (`pkp.ini` holds the gameplay mods' switches).

Back up `save/` (with the archives in it) and any `save-archive/` (copy them to your computer) before you update, replace or delete the title.

An update of the title replaces `eboot.bin`, and whatever else the update notes name. Copying the whole newly built folder over
the old one also replaces `controls.ini` and `pkp.ini` with the build's own, so your settings go back to the defaults; copy only the files
the update names to keep them. When `sce_sys/param.json` changes, register the folder again: the console reads it when the title
is registered, not when it starts.

## Playing

- The game's own Settings screen has the port's settings: resolution follows the GPU at 4K, the frame rate is a locked 60 (up to
  120 with the 120 Hz mode below), HDR follows the TV. The title tunes the frame rate, the resolution and the graphics itself, so the
  screen has no rows for them (and no Graphics tab). Settings > Controller has **Button Icons** (PlayStation's from the start) and
  **Face Buttons** (Cross or Circle confirms). Settings > Game has **Start a new game** and **Restore a save**; nothing
  is deleted, old saves go to your `save/<id>-archive/`.
- Every start takes about 40 seconds to reach the title screen. Nothing is translated on the console.
- Close the game from its own menu (Save and Quit), or with the PS button and Close Game after saving.

### 120 Hz (optional)

In the game, open Settings > Display > Refresh Rate, pick **120 Hz**, and restart the game. It needs a TV and an HDMI port that take
120 Hz at the output's resolution (4K at 120 Hz needs HDMI 2.1), and the PS5's 120 Hz output allowed in its Screen and Video
settings; otherwise the picture stays at 60 Hz. At 120 Hz the dynamic resolution aims for 120 fps: expect it near 120 in quiet
places and between 60 and 120 in busy ones. Pick **60 Hz** and restart to go back to a locked 60.

### Diagnostics the title writes

The title writes diagnostics into its own folder: `soak.jsonl`, every counter every 10 seconds (up to about 64 MiB: past 32 MiB it
becomes `soak.jsonl.1` and a new file starts). A crash or freeze report is written beside `eboot.bin` too. To turn the counters off,
set this key in `PPSA99742/pkp.ini` to nothing (`SHA256SUMS` then lists `pkp.ini` as changed):

```ini
[diag]
soak_csv =
```

A `shots/` folder left by an older build (a screenshot at each start-up stage and every 5 minutes) is no longer written and can be
deleted.

## If something goes wrong

| | |
|---|---|
| The build stops at "toolchain" | Is Docker running (`docker info`; on a Mac `colima status`), and can you use it without `sudo` (Linux)? Are `meson`, `ninja` and LLVM installed? The log names the step. |
| The build refuses the ExeFS | It is not update 2.0.1a. Dump the game again with the update installed. |
| The build refuses the RomFS ("holds N files of M bytes") | `--romfs` is not the complete RomFS of update 2.0.1a (the update applied over the base game). The check runs first, in seconds; macOS files such as `.DS_Store` are ignored. |
| "shader archive" fails | `--spirv` must be the `spirv/` folder of a cache Recompia made from the same dump (step 1), with `results.tsv` in it and, for a packed cache, `spirv.archive/` beside it: copy the whole `shader_cache/` folder. If it names shaders that are missing or damaged, copy the folder again with Recompia closed, or press Play once more in Recompia. |
| The title closes at start | A file did not copy whole: check `SHA256SUMS` on the console. |
| A black screen | Wait: every start takes about 40 seconds to reach the title screen. |

## Legal

This project contains no game code, game files, console firmware or keys. The title it builds links free software under
GPL-3.0-or-later (the PS5 payload SDK's platform layer, PS5_Vulkan's start-up code), so the parts that are not the game are
GPL-3.0-or-later as a whole; `LEGAL.txt` and `licenses/` in the title folder list them, and the release's source archives (listed
in its `SOURCES.txt`) hold the source of every one. The game and its code belong to their owners; this project is not affiliated
with or endorsed by them or by Sony Interactive Entertainment. "PlayStation" and "PS5" are trademarks of Sony Interactive
Entertainment Inc.
