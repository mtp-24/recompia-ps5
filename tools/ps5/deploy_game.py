#!/usr/bin/env python3
"""List what the game's PS5 title folder holds, with the SHA-256 of every file: the manifest a person uses to copy and check it.

It uploads nothing and touches no console: it reads the files on this machine, checks that they are the finished outputs of the build
and the data tools, and writes the list. Copying is done by the person running the console (docs/ps5/DESIGN.md section 3).

The title folder, /data/homebrew/<TITLE_ID>/ on the console (/app0 to the title), holds:
  eboot.bin, sce_sys/, sce_module/, LEGAL.txt, licenses/   the linked title (tools/ps5/build_game.py: <work>/dist/m2b-game/<TITLE_ID>/)
  game.nup                                                 the ExeFS and RomFS package (tools/ps5/make_nup.py)
  assets/prompts/prompt_icons.pak, README.txt, LICENSE-Kenney-InputPrompts.txt
                                                           the button icon pack (runtime/assets/prompts: Kenney's Input Prompts, CC0)
  shader_cache/spirv/results.tsv, shader_cache/spirv.archive/*.pack
                                                           the shader archive (tools/ps5/pack_shaders.py)
  pkp.ini, controls.ini                                    the title's settings (game-build/ps5/; --profile picks them, PROFILES:
                                                           boot and play take pkp.ini and pkp-play.ini with controls.ini, the
                                                           title's factory values (play120: controls-120.ini, the
                                                           factory values at the 120 Hz refresh rate);
                                                           lazy-test, walk and bench take theirs with
                                                           controls-30.ini (30 fps); bench60 and bench60-high take pkp-bench.ini
                                                           with controls-60.ini or -60-high.ini; bench4k, bench4k-fixed and
                                                           bench4k-high take pkp-bench4k.ini with controls.ini, -4k-fixed.ini or
                                                           -4k-high.ini; bench4k-submit is bench4k with [nvn] submit_thread on; bench4k-hdr and bench4k-sdr
                                                           (controls-4k-sdr.ini: [hdr] mode = off) are bench4k with the present
                                                           pass's GPU time logged ([gfx] log_fps), the pair that measures HDR's cost. bench60-pan,
                                                           bench60-pan-lod and bench4k-pan take bench60's or bench4k's with the
                                                           PROFILE_EXTRA lines added, written as <work>/dist/m3-deploy/pkp.ini)
  save/, pipeline/                                         empty folders the game writes (pkp.ini [fs] save_dir, [nvn] pipeline_cache)
  walk.nxs or pan.nxs, save/account/...                    walk and the bench profiles: the folder --run names (outside git), copied as
                                                           it is: the script (tools/ps5/walk_script.py, or pan_script.py for the
                                                           -pan profiles) and the game save
Refused: an unfinished output (game.nup.part, shader_cache.part/), anything in shader_cache/ but results.tsv and the archive's
NNNNNN.pack segments, a hidden file (a name starting with a dot) or a symbolic link anywhere, and a sce_sys/ that differs from the M0
title's (the title's identity on the console stays the one already installed).

Writes <work>/dist/m3-deploy/manifest.tsv (destination, bytes, SHA-256, source) and <work>/dist/m3-deploy/SHA256SUMS (the
destination paths relative to the title folder, for `sha256sum -c` there), both outside the repository, and prints the totals.

Usage: python3 -I tools/ps5/deploy_game.py [--work TOOLCHAIN] [--data DIR] [--profile NAME [--run DIR]]   (NAME: a key of PROFILES)
"""

from __future__ import annotations

import argparse
import hashlib
import os
import re
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from build_titles import TITLE_ID  # noqa: E402
from setup_toolchain import DEFAULT_WORK  # noqa: E402

ROOT = HERE.parents[1]
TITLE_BUILD = "m2b-game"    # build_game.py's NAME
# The sources of /app0/pkp.ini and /app0/controls.ini, by profile.
PROFILES = {
    "boot": ("pkp.ini", "controls.ini"),
    "lazy-test": ("pkp-lazy-test.ini", "controls-30.ini"),
    "play": ("pkp-play.ini", "controls.ini"),
    "play120": ("pkp-play.ini", "controls-120.ini"),
    "walk": ("pkp-walk.ini", "controls-30.ini"),
    "bench": ("pkp-bench.ini", "controls-30.ini"),
    "bench60": ("pkp-bench.ini", "controls-60.ini"),
    "bench60-high": ("pkp-bench.ini", "controls-60-high.ini"),
    "bench4k": ("pkp-bench4k.ini", "controls.ini"),
    "bench4k-fixed": ("pkp-bench4k.ini", "controls-4k-fixed.ini"),
    "bench60-pan": ("pkp-bench.ini", "controls-60.ini"),
    "bench60-pan-lod": ("pkp-bench.ini", "controls-60.ini"),
    "bench4k-pan": ("pkp-bench4k.ini", "controls.ini"),
    "bench4k-submit": ("pkp-bench4k.ini", "controls.ini"),
    "bench4k-high": ("pkp-bench4k.ini", "controls-4k-high.ini"),
    "bench4k-hdr": ("pkp-bench4k.ini", "controls.ini"),
    "bench4k-sdr": ("pkp-bench4k.ini", "controls-4k-sdr.ini"),
}
# The pan stress runs: the bench profile's pkp.ini with these lines added at the end (a later key wins), written to
# <work>/dist/m3-deploy/pkp.ini. The camera-pan script instead of the walk, measured from the title screen: the load, the run to the
# view point and every turn, in 5 s windows so each half turn (6.5 s) has one of its own (tools/ps5/bench_marks.py puts the windows
# against the script's marks).
PAN = ("\n[test]\n; the camera-pan stress run (tools/ps5/pan_script.py)\nscript = pan.nxs\nout = pan\n"
       "\n[bench]\n; from the title screen: the load, the run to the view point and the turns\nskip_s = 0\nseconds = 300\n"
       "\n[diag]\n; the benchmark's (and the hitch log's) windows\nhitch_summary_s = 5\n"
       "\n[boot]\n; the measurement and up to two more windows\nend_after_s = 315\n")
PROFILE_EXTRA = {
    "bench60-pan": PAN,
    "bench60-pan-lod": PAN + "\n[pkp]\n; placed objects switch to their low-detail model at half the game's distance\nlod_distance = 0.5\n",
    "bench4k-pan": PAN,
    # [nvn] submit_thread on the PS5 (auto leaves it off there): the AGC submission's cost (4.75-6.8 ms a frame at a 4K output,
    # docs/ps5/DESIGN.md section 5.1) moves off the render thread; measured against bench4k
    "bench4k-submit": "\n[nvn]\n; submissions and presents on their own thread\nsubmit_thread = true\n",
    # the HDR output's cost: bench4k with HDR as the factory gives it (auto: HDR10 on an HDR TV) against bench4k-sdr ([hdr] mode = off),
    # on one eboot, each with the present pass's own GPU time logged every second; run as A B A B to see the runs' own spread
    "bench4k-hdr": "\n[gfx]\n; the present pass's GPU time (the output pass: the PQ encode in HDR), once a second\nlog_fps = 1\n",
    "bench4k-sdr": "\n[gfx]\n; the present pass's GPU time (the output pass: the sRGB encode in SDR), once a second\nlog_fps = 1\n",
}
WALK_RUN = ("walk.nxs", "save/account")   # what a --run folder must hold ([test] script, a game save)
PAN_RUN = ("pan.nxs", "save/account")
RUN_NEEDS = {name: PAN_RUN if PAN in PROFILE_EXTRA.get(name, "") else WALK_RUN for name in PROFILES
             if name == "walk" or name.startswith("bench")}
EMPTY_DIRS = ("save", "pipeline")
CONSOLE_DIR = f"/data/homebrew/{TITLE_ID}"
CACHE_FILES = re.compile(r"shader_cache/(spirv/results\.tsv|spirv\.archive/[0-9]{6}\.pack)")


def sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while chunk := f.read(8 << 20):
            h.update(chunk)
    return h.hexdigest()


def tree(base: Path, rel: str) -> list:
    """(destination, source) of every regular file under base, destination under rel; a symbolic link is refused."""
    out = []
    for dirpath, dirnames, filenames in os.walk(base):
        dirnames.sort()
        for name in dirnames:   # os.walk does not follow a linked folder: it would be left out silently
            if (Path(dirpath) / name).is_symlink():
                sys.exit(f"deploy_game: {Path(dirpath) / name} is a symbolic link")
        for name in sorted(filenames):
            src = Path(dirpath) / name
            if src.is_symlink() or not src.is_file():
                sys.exit(f"deploy_game: {src} is not a regular file")
            out.append((f"{rel}/{src.relative_to(base).as_posix()}".lstrip("/"), src))
    return out


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--work", type=Path, default=Path(os.environ.get("RECOMPIA_PS5_TOOLCHAIN", DEFAULT_WORK)),
                    help="tools/ps5/setup_toolchain.py's work folder")
    ap.add_argument("--data", type=Path, help="where make_nup.py and pack_shaders.py wrote (default: <work>/../ps5-data)")
    ap.add_argument("--profile", choices=sorted(PROFILES), default="boot", help="which settings go in as pkp.ini and controls.ini (default: boot)")
    ap.add_argument("--run", type=Path, help="walk and the bench profiles: the folder with walk.nxs (pan.nxs for the -pan profiles) and save/ that go into the title folder as they are")
    a = ap.parse_args()
    needs = RUN_NEEDS.get(a.profile, ())
    if bool(needs) != bool(a.run):
        sys.exit(f"deploy_game: --run goes with --profile {', '.join(RUN_NEEDS)} only, and those profiles need it")
    run = a.run.resolve() if a.run else None
    if run:
        if run == ROOT or ROOT in run.parents:
            sys.exit(f"deploy_game: {run} is inside the repository; a game save stays outside it")
        missing = [n for n in needs if not (run / n).exists()]
        if missing:
            sys.exit(f"deploy_game: {run} has no {', '.join(missing)}")
    work = a.work.resolve()
    data = (a.data or work.parent / "ps5-data").resolve()
    title = work / "dist" / TITLE_BUILD / TITLE_ID
    smoke_sys = work / "dist" / "m0-smoke" / TITLE_ID / "sce_sys"

    if not (title / "eboot.bin").is_file():
        sys.exit(f"deploy_game: {title} has no eboot.bin: run tools/ps5/build_game.py")
    for unfinished in (data / "game.nup.part", data / "shader_cache.part"):
        if unfinished.exists():
            sys.exit(f"deploy_game: {unfinished} is an unfinished output: finish or remove that run first")
    if not (data / "game.nup").is_file():
        sys.exit(f"deploy_game: {data} has no game.nup: run tools/ps5/make_nup.py")
    cache = data / "shader_cache"
    packs = sorted((cache / "spirv.archive").glob("*.pack")) if (cache / "spirv.archive").is_dir() else []
    if not (cache / "spirv/results.tsv").is_file() or not packs:
        sys.exit(f"deploy_game: {cache} is not a shader archive (spirv/results.tsv and spirv.archive/*.pack): run tools/ps5/pack_shaders.py")

    files = tree(title, "")
    if smoke_sys.is_dir():
        ours = {d: sha256(s) for d, s in files if d.startswith("sce_sys/")}
        smoke = {d: sha256(s) for d, s in tree(smoke_sys, "sce_sys")}
        if ours != smoke:
            sys.exit(f"deploy_game: {title / 'sce_sys'} differs from {smoke_sys}: the title's sce_sys must stay the installed one")
    else:
        print(f"deploy_game: no {smoke_sys} to compare sce_sys with", file=sys.stderr)
    # The button prompts draw the pad's own icons from this pack (PlayStation's on a DualSense); the runtime opens it from the working
    # folder, /app0/assets/prompts/ (src/gfx/play/prompts.cpp prompts_pack). Without it the game's own Switch icons stay.
    files += [(f"assets/prompts/{n}", ROOT / "runtime/assets/prompts" / n) for n in ("prompt_icons.pak", "README.txt", "LICENSE-Kenney-InputPrompts.txt")]
    files.append(("game.nup", data / "game.nup"))
    cache_files = tree(cache, "shader_cache")
    stray = [d for d, _ in cache_files if not CACHE_FILES.fullmatch(d)]
    if stray:
        sys.exit(f"deploy_game: {cache} holds files the title does not take ({', '.join(stray[:5])}): the archive is results.tsv and "
                 f"the .pack segments alone")
    files += cache_files
    pkp_ini, controls_ini = PROFILES[a.profile]
    out = work / "dist" / "m3-deploy"
    out.mkdir(parents=True, exist_ok=True)
    pkp_src = ROOT / "game-build/ps5" / pkp_ini
    if a.profile in PROFILE_EXTRA:
        made = out / "pkp.ini"
        with open(pkp_src, encoding="utf-8", newline="") as f:
            text = f.read()
        with open(made, "w", encoding="utf-8", newline="") as f:
            f.write(text + PROFILE_EXTRA[a.profile])
        pkp_src = made
    files.append(("pkp.ini", pkp_src))
    files.append(("controls.ini", ROOT / "game-build/ps5" / controls_ini))
    if run:
        files += tree(run, "")
    for dest, src in files:
        if any(part.startswith(".") for part in dest.split("/")):
            sys.exit(f"deploy_game: {src} is a hidden file: remove it from the folder")
        if src.is_symlink() or not src.is_file():
            sys.exit(f"deploy_game: {src} is not a regular file")
    dests = [d for d, _ in files]
    if len(dests) != len(set(dests)):
        sys.exit("deploy_game: two sources for one destination: " + ", ".join(sorted({d for d in dests if dests.count(d) > 1})))

    rows, sums, total = [], [], 0
    for dest, src in sorted(files):
        size = src.stat().st_size
        digest = sha256(src)
        total += size
        rows.append(f"{CONSOLE_DIR}/{dest}\t{size}\t{digest}\t{src}")
        sums.append(f"{digest}  {dest}")
    for d in EMPTY_DIRS:
        if any(dest.startswith(d + "/") for dest in dests):
            continue
        rows.append(f"{CONSOLE_DIR}/{d}/\t0\t(empty folder)\t-")
    (out / "manifest.tsv").write_text("destination\tbytes\tsha256\tsource\n" + "\n".join(rows) + "\n")
    (out / "SHA256SUMS").write_text("\n".join(sums) + "\n")
    empty = [d + "/" for d in EMPTY_DIRS if not any(dest.startswith(d + "/") for dest in dests)]
    print(f"deploy_game: {len(files)} files, {total:,} bytes ({total / 2**30:.2f} GiB), and the empty folders "
          f"{', '.join(empty)}, into {CONSOLE_DIR}/")
    for dest, src in files:
        if dest in ("eboot.bin", "game.nup", "pkp.ini", "controls.ini", "walk.nxs", "pan.nxs") or dest.startswith("save/"):
            print(f"  {dest}: {src.stat().st_size:,} bytes")
    print(f"  shader_cache/: {len(packs)} segments, {sum(p.stat().st_size for p in packs):,} bytes")
    print(f"deploy_game: wrote {out / 'manifest.tsv'} and {out / 'SHA256SUMS'}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
