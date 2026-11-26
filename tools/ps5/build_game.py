#!/usr/bin/env python3
"""Build the game for the PS5 from the player's own dump and link its title (M2b in docs/ps5/DESIGN.md). Nothing it makes goes into git.

  1. lift   recomp/games/pkp configured with runtime/cmake/ps5_toolchain.cmake: the toolchain's PS5 moves the guest base to
            0x1000000000 (runtime/cmake/guest_layout.cmake), so the module bases and the hook site lists are moved
            (game-build/release_b/guest_layout.py) and the lifter writes code for that layout; the shards are compiled for
            x86_64-sie-ps5 with the lifted code's flags (recomp/nxrecomp/compile_flags.py).
  2. game   game-build/ configured with the same toolchain: the runtime, the game layer (runtime/games/pkp) and src/pkp_main.cpp. Its
            pkp "executable" is the toolchain's link manifest.
  3. link   the manifest linked into a signed eboot.bin (build_runtime.link_manifest, ps5_link.py), with the post-link import check;
            the loaded size of the image is reported (PT_LOAD segments of the linked ELF).

This step makes no game data: game.nup and the shader archive come from make_nup.py and pack_shaders.py, and deploy_game.py puts
them in the title folder beside the eboot (docs/ps5/DESIGN.md section 1).

Output, all outside git:
  <root>/lift-ps5/<module>/        the generated C++        <root>/build/pkp-ps5/    the lifted libraries
  <root>/build/game-ps5/           the runtime and the game <toolchain>/dist/m2b-game/<TITLE_ID>/, <toolchain>/dist/m2b-game.sums
  <toolchain>/build/m2b-game/size.json   the image's segments and loaded size
<root> is the work folder beside the repository (the toolchain's parent by default).

Usage: python3 -I tools/ps5/build_game.py --exefs DIR [--work TOOLCHAIN] [--root DIR] [--deps DIR] [--python PY] [--jobs N]
"""

from __future__ import annotations

import argparse
import json
import os
import shutil
import struct
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import build_runtime  # noqa: E402
import build_titles  # noqa: E402
from setup_toolchain import DEFAULT_WORK  # noqa: E402

ROOT = HERE.parents[1]
NAME = "m2b-game"
DISK_FLOOR = 15 << 30   # docs/ps5/DESIGN.md section 3: stop when the Mac would have less free
MODULE_FILES = ("main", "sdk", "subsdk0", "rtld")
DUMP_HASHES = ROOT / "game-build/release_b/dump_hashes.json"   # the supported build: the player build checks the same table


def check_exefs(exefs: Path) -> None:
    """Stops unless every module of the ExeFS is the supported build's (SHA-256 against dump_hashes.json): the site lists and the
    game layer are written for that build alone, and another one would lift and link without a word."""
    want = json.loads(DUMP_HASHES.read_text())["sha256"]
    for m in MODULE_FILES:
        f = exefs / m
        if not f.is_file():
            sys.exit(f"build_game: {exefs} has no {m}")
        got = build_runtime.ps5_link.sha256(f)
        if got != want[m]:
            sys.exit(f"build_game: {f} is not the supported build's {m} (SHA-256 {got[:16]}..., {DUMP_HASHES.name} wants "
                     f"{want[m][:16]}...)")


def cached(build: Path, key: str) -> str:
    """A CMake cache value of `build`, or '' when the build is not configured or has no such entry."""
    cache = build / "CMakeCache.txt"
    if not cache.is_file():
        return ""
    for line in cache.read_text(errors="replace").splitlines():
        if line.startswith(key + ":"):
            return line.split("=", 1)[1]
    return ""


def load_segments(elf: Path) -> list:
    """(vaddr, filesz, memsz, flags) of every PT_LOAD of a 64-bit little-endian ELF."""
    with elf.open("rb") as f:
        head = f.read(64)
        if head[:4] != b"\x7fELF" or head[4] != 2 or head[5] != 1:
            sys.exit(f"build_game: {elf} is not a 64-bit little-endian ELF")
        phoff, = struct.unpack_from("<Q", head, 32)
        phentsize, phnum = struct.unpack_from("<HH", head, 54)
        f.seek(phoff)
        table = f.read(phentsize * phnum)
    out = []
    for i in range(phnum):
        p_type, p_flags, _, p_vaddr, _, p_filesz, p_memsz, _ = struct.unpack_from("<IIQQQQQQ", table, i * phentsize)
        if p_type == 1:
            out.append((p_vaddr, p_filesz, p_memsz, p_flags))
    return out


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--exefs", type=Path, required=True,
                    help="the dump's ExeFS (main, sdk, subsdk0, rtld), checked against game-build/release_b/dump_hashes.json")
    ap.add_argument("--work", type=Path, default=Path(os.environ.get("RECOMPIA_PS5_TOOLCHAIN", DEFAULT_WORK)),
                    help="tools/ps5/setup_toolchain.py's work folder")
    ap.add_argument("--root", type=Path, help="where the lift and the builds go (default: the toolchain folder's parent)")
    ap.add_argument("--deps", type=Path, help="NXRT_DEPS_DIR: where the runtime's pinned third-party archives are cached")
    ap.add_argument("--python", type=Path, help="Python with recomp/requirements.txt (NX_PYTHON); default: CMake's choice")
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 4)
    a = ap.parse_args()
    work = a.work.resolve()
    root = (a.root or work.parent).resolve()
    # Everything this script writes is derived from the game: none of it may land in the repository (a second net: .gitignore).
    for what, path in (("the toolchain folder (--work / RECOMPIA_PS5_TOOLCHAIN)", work), ("--root", root)):
        if path == ROOT or ROOT in path.parents:
            sys.exit(f"build_game: {what} {path} is inside the repository; game-derived output must stay outside it")
    exefs = a.exefs.resolve()
    check_exefs(exefs)
    free = shutil.disk_usage(root).free
    if free < DISK_FLOOR:
        sys.exit(f"build_game: {free >> 30} GiB free on the disk of {root}, below the {DISK_FLOOR >> 30} GiB floor")
    tc = build_titles.Toolchain(work)
    logs = work / "build" / "logs"
    logs.mkdir(parents=True, exist_ok=True)
    env = {**os.environ, "RECOMPIA_PS5_TOOLCHAIN": str(work)}
    toolchain = ROOT / "runtime/cmake/ps5_toolchain.cmake"
    common = ["-G", "Ninja", f"-DCMAKE_TOOLCHAIN_FILE={toolchain}", f"-DRECOMPIA_PS5_TOOLCHAIN={work}", "-DCMAKE_BUILD_TYPE=Release"]
    if a.python:
        common.append(f"-DNX_PYTHON={a.python.absolute()}")   # not resolve(): a venv's python is a symlink to the base interpreter

    # 1. lift and compile the modules. Configured on every run, so the arguments of this run are the ones used (the lift is a build step
    # that reruns when its input changes); a build folder made from another ExeFS is refused rather than silently relinked.
    lift_build = root / "build/pkp-ps5"
    was = cached(lift_build, "PKP_EXEFS")
    if was and Path(was).resolve() != exefs:
        sys.exit(f"build_game: {lift_build} was lifted from {was}; remove the folder to lift from {exefs}")
    # The vector registers in C locals too (NxRecomp.cmake NX_VEC_LOCALS, nxrecomp/config.py vec_locals): measured on the console only
    # (docs/ps5/GATES.md, 2.7 % less game CPU), so the PS5 build turns it on and the game config's default (off) stays for the PC.
    build_runtime.run(["cmake", "-S", ROOT / "recomp/games/pkp", "-B", lift_build, *common, f"-DPKP_EXEFS={exefs}",
                       f"-DPKP_GEN={root / 'lift-ps5'}", "-DNX_VEC_LOCALS=on"], logs / "pkp-configure.log", env)
    build_runtime.run(["cmake", "--build", lift_build, "--target", "pkp_modules", "-j", str(a.jobs)], logs / "pkp-build.log", env)

    # 2. the runtime, the game layer and the boot code. A developer build, like the Mac's: the test tooling is in, so unattended console
    # runs can drive the game with a [test] script (it does nothing while [test] is empty). The release builds' extras check is on
    # too (PROJECT.md 6.1: a gameplay mod that defaults off unless opt_in does not compile); it adds nothing to the binary.
    game_build = root / "build/game-ps5"
    cfg = ["cmake", "-S", ROOT / "game-build", "-B", game_build, *common, f"-DPKP_LIB_DIR={lift_build}", "-DNXRT_TESTTOOLS=ON",
           "-DPKP_GAMEPLAY_DEFAULTS_CHECK=ON"]
    if a.deps:
        cfg.append(f"-DNXRT_DEPS_DIR={a.deps.resolve()}")
    build_runtime.run(cfg, logs / "game-configure.log", env)
    build_runtime.run(["cmake", "--build", game_build, "--target", "pkp", "-j", str(a.jobs)], logs / "game-build.log", env)

    # 3. the title
    # The title holds the game's code: its notice says so, and that it must never be shared (not the test titles' notice).
    out = build_runtime.link_manifest(tc, game_build, "pkp", NAME, legal=HERE / "licenses/LEGAL.game.txt")
    if not out:
        return 1
    segs = load_segments(work / "build" / NAME / "link/pie.elf")
    page = 0x4000   # the kernel maps in 16 KiB pages
    loaded = sum(((v + mem + page - 1) // page - v // page) * page for v, _, mem, _ in segs)
    rx = sum(mem for _, _, mem, fl in segs if fl & 1)
    report = {
        "eboot_bytes": (out / "eboot.bin").stat().st_size,
        "loaded_bytes": loaded,
        "executable_bytes": rx,
        "segments": [{"vaddr": hex(v), "filesz": fs, "memsz": ms, "flags": "".join(c for c, b in (("r", 4), ("w", 2), ("x", 1)) if fl & b)}
                     for v, fs, ms, fl in segs],
    }
    (work / "build" / NAME / "size.json").write_text(json.dumps(report, indent=2) + "\n")
    print(f"build_game: loaded image {loaded / 2**20:.1f} MiB ({rx / 2**20:.1f} MiB executable) in {len(segs)} segments; "
          f"eboot.bin {report['eboot_bytes'] / 2**20:.1f} MiB")
    return 0


if __name__ == "__main__":
    sys.exit(main())
