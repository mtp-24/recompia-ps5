#!/usr/bin/env python3
"""A PS5 release, staged for one publish step: the source, a game-free test title, the corresponding source of every part
(GPL-3.0 section 6), and a check that nothing in it holds the game. It publishes nothing.

What a release is: players build the game title themselves from their own dump (tools/ps5/make_title.py, docs/ps5/PLAYERS.md),
so the release carries no game and no title made from one. It holds:
  recompia-ps5-<rev>-source.tar.gz    this repository at the release commit (git archive: the tracked files only)
  recompia-ps5-<rev>-test-title.zip   the M0 smoke title (tools/ps5/title/smoke_main.c, no game code): it opens the display through
                                      RADV, draws for 10 s and logs "M0 RESULT: PASS" to the kernel log, for checking a console
                                      before the 13 GB game copy. It links GPL-3.0-or-later parts, so the archives below go with it
  source/                             the source of every part a title links or the toolchain builds, with SOURCES.txt: the
                                      PS5_PayloadSDK fork (platform layer), PS5_Vulkan (start-up, link recipe, ps5-native-tool,
                                      libc.prx generator), PS5_Mesa (RADV, before this repository's tools/ps5/radv/ patches, which
                                      the source archive holds), Mesa's zlib wrap, zlib for ps5-native-tool, the payload SDK v0.42
                                      (crt, libc and the system library stubs) and the runtime's third-party archives
  SHA256SUMS                          of every file above
Every source archive comes from the toolchain's own download folder (setup_toolchain.py pins each by SHA-256) or the runtime's
dependency folder (runtime/cmake/gfx_deps.cmake pins), checked again here; the payload SDK's source is fetched by its pin.

The check, which must pass before anything is written to <out>: every file of the release, and every member of every archive in it
(tar in any of its compressions, gz, zip, recursively), is (1) refused by name when it looks like game data (an ExeFS module name,
.nup, .nso, .nca, .nsp, .xci, .spv, a shader archive segment, a romfs, exefs or lift-ps5 folder; outside source/, also an archive of a
kind it cannot open: .7z, .zst, .xz, .rar), (2) compared by SHA-256 with every file of the player's dump given with --exefs and
--romfs, and (3) searched for byte samples of that dump: 16 windows of 64 bytes from each ExeFS module and 2 from every RomFS file.
One hit stops the release and removes what it staged.

The test title is built again from this checkout first (build_titles.py --only m0-smoke), so the binary is the source archive's.

Usage: python3 -I tools/ps5/release_ps5.py --exefs DUMP/exefs --romfs DUMP/romfs --out DIR [--work TOOLCHAIN] [--deps DIR]
                                          [--offline]
"""

from __future__ import annotations

import argparse
import gzip
import hashlib
import io
import os
import re
import shutil
import subprocess
import sys
import tarfile
import zipfile
import zlib
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(HERE))
import build_radv  # noqa: E402
import setup_toolchain  # noqa: E402
from setup_toolchain import DEFAULT_WORK, PINS, fetch, fetch_url, sha256  # noqa: E402
from build_titles import TITLE_ID  # noqa: E402

# The payload SDK's own source at the release its binaries come from (the GitHub tag archive).
SDK_SOURCE = ("https://github.com/ps5-payload-dev/sdk/archive/refs/tags/v0.42.tar.gz",
              "83bd06b5ca578b1d8bdeb1f4e9dcfe798a19a6f9fd31abc24801ea8859e113e0")
# The runtime's third-party archives (runtime/cmake/gfx_deps.cmake URL_HASH), as its dependency folder keeps them.
# name in the dependency folder: (SHA-256, name in the release)
DEPS = {
    "SDL3-3.4.18.tar.gz": ("9c75cf16330322c217dedd2e0609f1124f1b54b8633e763467b4684d0f4334a3", "SDL3-3.4.18.tar.gz"),
    "zstd-1.5.7.tar.gz": ("eb33e51f49a15e023950cd7825ca74a4a2b43db8354825ac24fc1b7ee09e6fa3", "zstd-1.5.7.tar.gz"),
    "v1.92.9b.zip": ("e1c46d676c2bcb7ced847ba27f50553e33a19db97b3cadaec7f8be64449139f8", "imgui-1.92.9b.zip"),
    "v3.4.0.zip": ("ce9a61ea5e72284ac9ccc152c214eef381ab57bfd7383f20232e5a652e3afda6", "VulkanMemoryAllocator-3.4.0.zip"),
}
# Game data by name: a file named as an ExeFS module, a package, a dump format, a shader or a shader archive's file; a folder named as
# a dump's or a lift's.
GAME_FILES = re.compile(r"(^|/)(main|sdk|subsdk\d|rtld|main\.npdm)$|\.(nup|nso|nca|nsp|xci|nro|spv)$|(^|/)\d{6}\.pack$|"
                        r"(^|/)results\.tsv$", re.IGNORECASE)
GAME_DIRS = re.compile(r"(^|/)(romfs|exefs|lift-ps5)(/|$)", re.IGNORECASE)
# Archives the check cannot open: refused outside source/ (inside source/ their bytes are searched as they are).
OPAQUE = re.compile(r"\.(7z|zst|xz|rar|lz4|bz2)$", re.IGNORECASE)
SAMPLE = 16   # windows from each ExeFS module


class Refused(Exception):
    pass


def say(msg: str) -> None:
    print(f"release_ps5: {msg}", flush=True)


def git(*args: str) -> str:
    return subprocess.run(["git", "-C", str(ROOT), *args], capture_output=True, text=True, check=True).stdout.strip()


# ---- the game-data check

def dump_files(exefs: Path, romfs: Path) -> list[Path]:
    return [p for root in (exefs, romfs) for p in sorted(root.rglob("*")) if p.is_file()]


def digests(files: list[Path]) -> dict[str, str]:
    """SHA-256 of every file of the dump: a copy of one, whole, anywhere in the release is found by its digest."""
    return {sha256(f): str(f) for f in files}


def samples(exefs: Path, romfs: Path) -> list[tuple[str, bytes]]:
    """Byte windows of the dump: SAMPLE from each ExeFS module (its middle 80 %), two from every RomFS file. Windows of one repeated byte
    (padding) and files under 4 KiB (which the digests cover) are skipped."""
    out: list[tuple[str, bytes]] = []

    def take(f: Path, n: int, label: str) -> None:
        size = f.stat().st_size
        if size < 4096:
            return
        with f.open("rb") as h:
            for i in range(n):
                h.seek(size // 10 + (size * 8 // 10) * i // max(n, 1))
                b = h.read(64)
                if len(b) == 64 and len(set(b)) > 8:
                    out.append((f"{label}+{h.tell() - 64:#x}", b))
    for m in ("main", "sdk", "subsdk0", "rtld"):
        if (exefs / m).is_file():
            take(exefs / m, SAMPLE, f"exefs/{m}")
    for f in sorted(p for p in romfs.rglob("*") if p.is_file()):
        take(f, 2, f"romfs/{f.relative_to(romfs)}")
    if len(out) < 100:
        raise Refused(f"only {len(out)} samples from the dump: are --exefs and --romfs the dump's folders?")
    return out


def members(name: str, data: bytes, top: bool = True):
    """(name, bytes) of a file and, recursively, of the members of the archives it is. A release file that is not the archive its name
    says is refused; a member inside an archive that is not (a test file of a source tree) is searched as it is."""
    yield name, data
    try:
        if name.endswith((".tar.gz", ".tgz", ".tar", ".tar.xz", ".txz", ".tar.bz2", ".tbz2")):
            with tarfile.open(fileobj=io.BytesIO(data), mode="r:*") as t:
                for m in t.getmembers():
                    if m.isfile():
                        yield from members(f"{name}/{m.name}", t.extractfile(m).read(), False)
                    elif m.isdir():
                        yield f"{name}/{m.name}/", b""
        elif name.endswith(".zip"):
            with zipfile.ZipFile(io.BytesIO(data)) as z:
                for m in z.infolist():
                    yield from members(f"{name}/{m.filename}", b"" if m.is_dir() else z.read(m), False)
        elif name.endswith(".gz"):
            yield from members(name[:-3], gzip.decompress(data), False)
    except (tarfile.TarError, zipfile.BadZipFile, OSError, EOFError, zlib.error) as e:
        if top:
            raise Refused(f"{name} cannot be read as the archive its name says ({e}): refused")


def check_no_game(stage: Path, probes: list[tuple[str, bytes]], whole: dict[str, str]) -> int:
    n = 0
    for f in sorted(p for p in stage.rglob("*") if p.is_file()):
        rel = str(f.relative_to(stage))
        # The names are checked everywhere but in source/: those archives are upstream's published sources, each matching its pin, and
        # hold shaders and folders of their own (a probe's pixel.spv); their bytes are searched like every other file's.
        by_name = not rel.startswith("source/")
        for name, data in members(rel, f.read_bytes()):
            n += 1
            if by_name and (GAME_DIRS.search(name) or (not name.endswith("/") and (GAME_FILES.search(name) or OPAQUE.search(name)))):
                raise Refused(f"{name} looks like game data by its name, or is an archive the check cannot open")
            if data and hashlib.sha256(data).hexdigest() in whole:
                raise Refused(f"{name} is a copy of the dump's {whole[hashlib.sha256(data).hexdigest()]}")
            for label, b in probes:
                if data and b in data:
                    raise Refused(f"{name} holds bytes of the dump ({label})")
    return n


# ---- the parts

def stage_release(work: Path, deps: Path, stage: Path, offline: bool) -> list[str]:
    rev = git("rev-parse", "--short=12", "HEAD")
    if git("status", "--porcelain", "--untracked-files=no"):
        raise Refused("the checkout has uncommitted changes: a release is made from a commit")
    lines = [f"The source of the parts of Recompia PS5 {rev} (each file's SHA-256 is in ../SHA256SUMS).", ""]
    # this repository
    src = stage / f"recompia-ps5-{rev}-source.tar.gz"
    tar = subprocess.run(["git", "-C", str(ROOT), "archive", "--format=tar", f"--prefix=recompia-ps5-{rev}/", "HEAD"],
                         capture_output=True, check=True).stdout
    with gzip.GzipFile(src, "wb", mtime=0) as gz:
        gz.write(tar)
    # the test title
    r = subprocess.run([sys.executable, "-I", str(HERE / "build_titles.py"), "--work", str(work), "--only", "m0-smoke"],
                       capture_output=True, text=True)
    if r.returncode:
        raise Refused(f"the test title did not build: {(r.stdout + r.stderr).strip()[-500:]}")
    title = work / "dist" / "m0-smoke" / TITLE_ID
    with zipfile.ZipFile(stage / f"recompia-ps5-{rev}-test-title.zip", "w", zipfile.ZIP_DEFLATED) as z:
        for f in sorted(p for p in title.rglob("*") if p.is_file()):
            z.write(f, f"{TITLE_ID}/{f.relative_to(title)}")
    # the parts' source
    out = stage / "source"
    out.mkdir()
    for name, what in (("src-platform", "PS5_PayloadSDK fork at 611893fc25ef (platform layer, SDK headers and wrappers; GPL-3.0-or-later)"),
                       ("src-ps5-vulkan", "PS5_Vulkan at 7f492b4c6f67 (start-up code, link recipe, ps5-native-tool, libc.prx "
                                          "generator; GPL-3.0-or-later)"),
                       ("src-radv", "PS5_Mesa at 0f86253f674c (RADV, ACO, NIR, Mesa's Vulkan runtime; MIT and per-file licences); the "
                                    "title's RADV is this tree with tools/ps5/radv/*.patch of the source archive applied in name order "
                                    "(tools/ps5/build_radv.py)"),
                       ("zlib-1.3.2", "zlib 1.3.2 (in ps5-native-tool; Zlib)")):
        f = fetch(work, name, True)
        shutil.copy2(f, out / f.name)
        lines.append(f"{f.name}: {what}; from {PINS[name][0]}")
    for name, (url, want) in build_radv.ZLIB_WRAP.items():
        f = fetch_url(url, want, work / "build" / "radv" / "dl" / name, offline)
        shutil.copy2(f, out / name)
        lines.append(f"{name}: Mesa's zlib wrap (zlib 1.3.1 in RADV's shader cache; Zlib); from {url}")
    sdk = fetch_url(*SDK_SOURCE, work / "dl" / "payload-sdk-source" / "ps5-payload-sdk-v0.42.tar.gz", offline)
    shutil.copy2(sdk, out / sdk.name)
    lines.append(f"{sdk.name}: the PS5 payload SDK v0.42 (crt, libc and the system library stubs a title links; GPL-3.0-or-later); "
                 f"from {SDK_SOURCE[0]}")
    for name, (want, as_name) in DEPS.items():
        f = deps / name
        if not f.is_file() or sha256(f) != want:
            raise Refused(f"{f} is missing or does not match runtime/cmake/gfx_deps.cmake's pin (a desktop or PS5 build "
                     f"with --deps {deps} fetches it)")
        shutil.copy2(f, out / as_name)
        lines.append(f"{as_name}: a third-party archive of the runtime (runtime/cmake/gfx_deps.cmake, runtime/THIRD_PARTY_NOTICES.md)")
    lines += ["", "LLVM's libc++, libc++abi, libunwind and compiler-rt builtins (Apache-2.0 WITH LLVM-exception): "
              "https://github.com/llvm/llvm-project: libc++, libc++abi and libunwind of LLVM 18.1.8 as shipped prebuilt in the "
              "payload SDK v0.42 release, the builtins as Pit Stop's ps5-0.2.1 builder ships them.",
              "The Vulkan headers and volk (vulkan-sdk-1.4.363.0 tags of KhronosGroup/Vulkan-Headers and zeux/volk): header-only, "
              "permissive; see runtime/THIRD_PARTY_NOTICES.md."]
    (out / "SOURCES.txt").write_text("\n".join(lines) + "\n")
    return lines


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--exefs", type=Path, required=True, help="your dump's ExeFS: its bytes must not be in the release")
    ap.add_argument("--romfs", type=Path, required=True, help="your dump's RomFS: its bytes must not be in the release")
    ap.add_argument("--out", type=Path, required=True, help="where the release is staged (outside the repository)")
    ap.add_argument("--work", type=Path, default=Path(os.environ.get("RECOMPIA_PS5_TOOLCHAIN", DEFAULT_WORK)))
    ap.add_argument("--deps", type=Path, help="the runtime's dependency folder (NXRT_DEPS_DIR; default: deps/ beside the toolchain folder)")
    ap.add_argument("--offline", action="store_true")
    a = ap.parse_args()
    out = a.out.resolve()
    if out == ROOT or ROOT in out.parents:
        sys.exit("release_ps5: --out must be outside the repository")
    if out.exists() and any(out.iterdir()):
        sys.exit(f"release_ps5: {out} is not empty")
    stage = out.with_name(out.name + ".part")
    if stage.exists():
        shutil.rmtree(stage)
    stage.mkdir(parents=True)
    try:
        work = a.work.resolve()
        stage_release(work, (a.deps or work.parent / "deps").resolve(), stage, a.offline)
        probes = samples(a.exefs, a.romfs)
        whole = digests(dump_files(a.exefs, a.romfs))
        n = check_no_game(stage, probes, whole)
    except (setup_toolchain.Failed, Refused) as e:
        shutil.rmtree(stage, ignore_errors=True)
        sys.exit(f"release_ps5: {e}: nothing was kept")
    say(f"no game data: {n} files and archive members checked by name, against the SHA-256 of the dump's {len(whole)} files and "
        f"against {len(probes)} byte samples of it")
    # one flat list of names, as a release's assets are uploaded (source/ files under their own names: no name is used twice)
    files = sorted(p for p in stage.rglob("*") if p.is_file())
    if len({f.name for f in files}) != len(files):
        shutil.rmtree(stage, ignore_errors=True)
        sys.exit("release_ps5: two files of the release have the same name: their assets would collide")
    sums = [f"{sha256(f)}  {f.name}" for f in files]
    (stage / "SHA256SUMS").write_text("\n".join(sums) + "\n")
    out.mkdir(parents=True, exist_ok=True)
    for p in stage.iterdir():
        p.rename(out / p.name)
    stage.rmdir()
    say(f"staged in {out}: {len(sums)} files; nothing was published")
    return 0


if __name__ == "__main__":
    sys.exit(main())
