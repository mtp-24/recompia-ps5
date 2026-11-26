#!/usr/bin/env python3
"""The player's one command: your own dump in, the PS5 title folder out, ready to copy to the console.

  python3 -I tools/ps5/make_title.py --exefs DUMP/exefs --romfs DUMP/romfs --spirv SHADERS/spirv --out DIR

Every step is one of the tools beside this one; this runs them in order on this machine, stops at the first failure with its log,
and skips a step whose output is already complete (a second run after a failure goes on where it stopped):

  0. checks      in seconds, before the long steps: pack_shaders.py --check-only finds every translated shader of --spirv (loose
                 or in its spirv.archive/) with the Python 3.14 step 5 needs (skipped once the shader archive is made), and
                 make_nup.py --check-only checks the ExeFS's hashes and the RomFS's file count and size (skipped once game.nup is
                 made: the RomFS is not read again)
  1. toolchain   setup_toolchain.py: the PS5 toolchain from pinned downloads and sources (RADV from source; needs docker running)
  2. host tools  nxrt_nup_list and nxrt_shader_archive_check, from a desktop build of runtime/ (the two checks below read the data
                 back through the runtime's own readers)
  3. game        build_game.py: the ExeFS checked against game-build/release_b/dump_hashes.json, lifted, compiled and linked into
                 the title (eboot.bin, sce_sys/, sce_module/, licences)
  4. data        make_nup.py: the ExeFS and RomFS in one stored package (game.nup), read back through the runtime's reader
  5. shaders     pack_shaders.py: the translated shader cache (--spirv: the spirv/ folder of a cache the desktop Recompia launcher
                 made from the same dump, with its results.tsv; stored as loose files, packed or partly packed, its spirv.archive/
                 beside it is read too) in a shader archive, read back through the runtime's shader cache
  6. folder      deploy_game.py --profile play lists the title folder; it is assembled in <out>/<TITLE_ID>/ (files cloned or linked
                 where the disk allows, else copied) with SHA256SUMS, and the empty save/ and pipeline/ folders

Everything this makes holds the game: it stays on this machine and on your console. Never share it.

Usage: python3 -I tools/ps5/make_title.py --exefs DIR --romfs DIR --spirv DIR --out DIR [--work DIR] [--jobs N]
"""

from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(HERE))
from build_titles import TITLE_ID  # noqa: E402
from setup_toolchain import DEFAULT_WORK  # noqa: E402

# the lift and builds (~5 GiB), game.nup (7 GiB), the shader archive (6 GiB) and its check (2 GiB at a time), the title folder
# (13 GiB), margin. The source cache (--spirv) is not counted: it is wherever the player copied it.
DISK_NEEDED = 60 << 30


def say(msg: str) -> None:
    print(f"make_title: {msg}", flush=True)


def step(name: str, cmd: list, log: Path, env: dict | None = None) -> None:
    say(f"{name} ...")
    log.parent.mkdir(parents=True, exist_ok=True)
    with log.open("w") as f:
        r = subprocess.run([str(c) for c in cmd], stdout=f, stderr=subprocess.STDOUT, env=env)
    if r.returncode:
        tail = log.read_text(errors="replace").strip().splitlines()[-25:]
        sys.exit(f"make_title: {name} failed (exit {r.returncode}); the end of {log}:\n" + "\n".join(tail))


def python314() -> str:
    """pack_shaders.py needs Python 3.14 (compression.zstd)."""
    for c in ("python3.14", "python3.15", "python3"):
        p = shutil.which(c)
        if p and subprocess.run([p, "-c", "import compression.zstd"], capture_output=True).returncode == 0:
            return p
    sys.exit("make_title: Python 3.14 or later is needed for the shader archive (brew install python@3.14)")


def tree_size(folder: Path) -> int:
    """Bytes of the files under folder (0 when there is none)."""
    return sum(f.stat().st_size for f in folder.rglob("*") if f.is_file()) if folder.is_dir() else 0


def link_or_copy(src: Path, dst: Path) -> None:
    dst.parent.mkdir(parents=True, exist_ok=True)
    if dst.exists():
        dst.unlink()
    if ROOT in src.parents:   # a repository file (the settings): a hard link would let an edit of the title's copy change it
        shutil.copy2(src, dst)
        return
    if sys.platform == "darwin" and subprocess.run(["cp", "-c", str(src), str(dst)], capture_output=True).returncode == 0:
        return   # an APFS clone: no space used until one of the two changes
    try:
        os.link(src, dst)
    except OSError:
        shutil.copy2(src, dst)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--exefs", type=Path, required=True, help="your dump's ExeFS (main, main.npdm, sdk, subsdk0, rtld) of the supported update")
    ap.add_argument("--romfs", type=Path, required=True, help="your dump's complete RomFS (the update over the base game)")
    ap.add_argument("--spirv", type=Path, required=True,
                    help="a translated shader cache's spirv/ folder (with results.tsv), made from the same dump by the Recompia launcher; "
                         "a packed cache's spirv.archive/ beside it is read too")
    ap.add_argument("--out", type=Path, required=True, help="where the title folder goes: <out>/" + TITLE_ID)
    ap.add_argument("--work", type=Path, help="the work folder (default: recompia-ps5-work beside the repository)")
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 4)
    a = ap.parse_args()
    # the default work folder sits beside the repository; for a checkout nested in another one that would be inside the outer one
    if a.work is None and any((p / ".git").exists() for p in ROOT.parents):
        sys.exit("make_title: this checkout is inside another git checkout: give --work (a folder outside every checkout)")
    work = (a.work or DEFAULT_WORK.parent).resolve()
    toolchain = work / "toolchain"
    out = a.out.resolve()
    for what, p in (("--work", work), ("--out", out)):
        if p == ROOT or ROOT in p.parents:
            sys.exit(f"make_title: {what} {p} is inside the repository: what this makes holds the game, keep it outside")
    for what, p in (("--exefs", a.exefs), ("--romfs", a.romfs), ("--spirv", a.spirv)):
        if not p.is_dir():
            sys.exit(f"make_title: {what} {p} is not a folder")
    if not (a.spirv / "results.tsv").is_file():
        sys.exit(f"make_title: {a.spirv} has no results.tsv: give the spirv/ folder of a translated shader cache")
    work.mkdir(parents=True, exist_ok=True)
    data = work / "ps5-data"
    shaders_made = (data / "shader_cache" / "spirv" / "results.tsv").is_file()
    # an unfinished shader archive of an earlier run is removed by pack_shaders.py before it writes: its room counts as free
    free = shutil.disk_usage(work).free + (0 if shaders_made else tree_size(data / "shader_cache.part"))
    # the whole need on a first run; a run that resumes after the data were made needs only the builds' room
    data_made = (data / "game.nup").is_file() and shaders_made
    need = (15 << 30) if data_made else DISK_NEEDED
    if free < need:
        sys.exit(f"make_title: {free >> 30} GiB free on the disk of {work}; about {need >> 30} GiB are needed")
    logs = work / "make_title-logs"
    env = {**os.environ, "RECOMPIA_PS5_TOOLCHAIN": str(toolchain)}
    py = sys.executable

    # 0. the shader cache, before the long steps: Python 3.14 for pack_shaders.py, and every translated shader found, loose or in the
    # spirv.archive/ beside --spirv (the table and the archive's indexes are read, not the shaders). Skipped once step 5 is done.
    py314 = None
    if not shaders_made:
        py314 = python314()
        step("shader cache check", [py314, "-I", HERE / "pack_shaders.py", "--check-only", "--spirv", a.spirv.resolve()],
             logs / "0-shader-check.log", env)

    # 0. the dump, before the long steps: the ExeFS's hashes and the RomFS's file count and size (make_nup checks both again as it packs).
    # Once game.nup is made the RomFS is not read again, so a resumed run does not need it in place.
    if not (work / "ps5-data" / "game.nup").is_file():
        step("dump check", [py, "-I", HERE / "make_nup.py", "--check-only", "--exefs", a.exefs.resolve(), "--romfs", a.romfs.resolve()],
             logs / "0-dump-check.log", env)

    # 1. the toolchain (setup_toolchain.py reuses what it already made)
    step("toolchain", [py, "-I", HERE / "setup_toolchain.py", "--work", toolchain], logs / "1-toolchain.log", env)
    # the game-free test title: its sce_sys/ is the one every title of this ID carries (build_game and deploy_game compare with it),
    # and it checks a console before the large copy (docs/ps5/PLAYERS.md)
    step("test title", [py, "-I", HERE / "build_titles.py", "--work", toolchain, "--only", "m0-smoke"], logs / "1-test-title.log", env)

    # 2. the host tools, from a desktop build of the runtime. They open no window, so on Linux SDL is built with no window system:
    # its X11 and Wayland back ends each need development packages a build machine (a server, WSL2) seldom has.
    host = work / "build" / "host-tools"
    no_windows = ["-DSDL_X11=OFF", "-DSDL_WAYLAND=OFF", "-DSDL_UNIX_CONSOLE_BUILD=ON"] if sys.platform.startswith("linux") else []
    step("host tools (configure)", ["cmake", "-S", ROOT / "runtime", "-B", host, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
                                    "-DNXRT_BUILD_GAMES=OFF", "-DNXRT_TESTTOOLS=OFF", f"-DNXRT_DEPS_DIR={work / 'deps'}", *no_windows],
         logs / "2-host-configure.log", env)
    step("host tools (build)", ["cmake", "--build", host, "--target", "nxrt_nup_list", "nxrt_shader_archive_check", "-j",
                                str(a.jobs)], logs / "2-host-build.log", env)

    # 3. the game: lift, compile, link. The lifter runs in a venv of its own with recomp/requirements.txt.
    lift_py = work / "venv-lift" / "bin" / "python"
    lift_ok = work / "venv-lift" / ".requirements-installed"   # written only once the packages are in
    if not lift_ok.is_file():
        host_py = next(filter(None, map(shutil.which, ("python3.13", "python3.14", "python3.12"))), None)
        if not host_py:
            sys.exit("make_title: the lifter needs Python 3.12 to 3.14 (brew install python@3.13)")
        step("lifter's Python (venv)", [host_py, "-m", "venv", "--clear", work / "venv-lift"], logs / "3-venv.log", env)
        step("lifter's Python (packages)", [lift_py, "-m", "pip", "install", "-q", "--disable-pip-version-check", "-r",
                                            ROOT / "recomp" / "requirements.txt"], logs / "3-venv-packages.log", env)
        lift_ok.write_text((ROOT / "recomp" / "requirements.txt").read_text())
    step("game (lift, compile and link; the first run takes a while)",
         [py, "-I", HERE / "build_game.py", "--exefs", a.exefs.resolve(), "--work", toolchain, "--root", work,
          "--deps", work / "deps", "--python", lift_py, "--jobs", str(a.jobs)], logs / "3-game.log", env)

    # 4. the game data package
    if not (data / "game.nup").is_file():
        step("game data (game.nup)", [py, "-I", HERE / "make_nup.py", "--exefs", a.exefs.resolve(), "--romfs", a.romfs.resolve(),
                                      "--out", data / "game.nup", "--lister", host / "nxrt_nup_list"], logs / "4-nup.log", env)
    else:
        say(f"game data: {data / 'game.nup'} is there (delete it to make it again)")

    # 5. the shader archive
    if not (data / "shader_cache" / "spirv" / "results.tsv").is_file():
        step("shaders (shader archive)", [py314 or python314(), "-I", HERE / "pack_shaders.py", "--spirv", a.spirv.resolve(),
                                          "--out", data, "--checker", host / "nxrt_shader_archive_check"], logs / "5-shaders.log", env)
    else:
        say(f"shaders: {data / 'shader_cache'} is there (delete it to make it again)")

    # 6. the title folder
    step("title folder (listing)", [py, "-I", HERE / "deploy_game.py", "--work", toolchain, "--data", data, "--profile", "play"],
         logs / "6-listing.log", env)
    # manifest.tsv: a header row, then destination, bytes, SHA-256, source; an empty folder is a destination ending in / with source -
    manifest = toolchain / "dist" / "m3-deploy" / "manifest.tsv"
    dest_root = out / TITLE_ID
    prefix = f"/data/homebrew/{TITLE_ID}/"
    rows = [line.split("\t") for line in manifest.read_text().splitlines()[1:] if line.strip()]
    files = [r for r in rows if not r[0].endswith("/")]
    need = sum(int(r[1]) for r in files)
    out.mkdir(parents=True, exist_ok=True)
    # on the work folder's disk the files are cloned or linked (no room taken); on another disk they are copied
    if os.stat(out).st_dev != os.stat(work).st_dev and shutil.disk_usage(out).free < need + (2 << 30):
        sys.exit(f"make_title: the disk of {out} has less room than the {need / 2**30:.1f} GiB the title folder takes")
    for dest, _size, _sha, src in rows:
        if not dest.startswith(prefix):
            sys.exit(f"make_title: unexpected destination {dest!r} in {manifest}")
        if dest.endswith("/"):
            (dest_root / dest[len(prefix):]).mkdir(parents=True, exist_ok=True)
        else:
            link_or_copy(Path(src), dest_root / dest[len(prefix):])
    # the checksums go in the title folder, where they are checked: their paths are relative to it
    shutil.copy2(toolchain / "dist" / "m3-deploy" / "SHA256SUMS", dest_root / "SHA256SUMS")
    say(f"done: {dest_root} ({len(files)} files, {need / 2**30:.1f} GiB, with SHA256SUMS)")
    say(f"copy the whole folder to /data/homebrew/{TITLE_ID}/ on the console and register it (docs/ps5/PLAYERS.md)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
