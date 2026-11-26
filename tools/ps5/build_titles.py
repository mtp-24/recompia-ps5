#!/usr/bin/env python3
"""Build the PS5 gate titles and the title launcher from source with the toolchain bundle.

  m0-smoke    M0: RADV presents on this firmware, and draws a triangle (title/smoke_main.c)
  m15-probe   M1.5: Recompia's memory pattern on the console (title/probe_main.c)
  m15b-lazy   M1.5b: lazy backing by faults, write-fault and kernel-copy behaviour, mprotect with busy threads, M1's
              write-watch work per frame (title/lazy_main.c)
  m3-paths    M3 preparation: which folders the title can write (title/paths_main.c)
  titlectl    the title launcher payload for elfldr (titlectl.c), the only ELF ever sent to the loader

The titles carry the same title ID, name, icon and param.json (TITLE_ID below; docs/ps5/DESIGN.md section 3 keeps to one
ID): one is installed and run, then its eboot.bin is replaced with another's. All end with LoadExec("exit")
(title_common.c says why).
Output, outside git:
  <work>/dist/<title>/<TITLE_ID>/   title folders
  <work>/dist/titlectl/titlectl.elf
  <work>/dist/SHA256SUMS           every file above

The triangle's SPIR-V is committed in title/tri_spirv.h; tools/ps5/gen_shaders.py makes it from title/shaders/.

Run tools/ps5/setup_toolchain.py first. Usage: python3 -I tools/ps5/build_titles.py [--work DIR] [--only NAME]
"""

from __future__ import annotations

import argparse
import json
import os
import shutil
import struct
import subprocess
import sys
import zlib
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import ps5_link  # noqa: E402
from setup_toolchain import DEFAULT_WORK  # noqa: E402

TITLE_ID = "PPSA99742"            # check that it is free on a console before the first install (docs/ps5/DESIGN.md section 3)
CONTENT_SUFFIX = "RECOMPIAPS5TEST0"
FLEXIBLE_MIB = 640                # Pit Stop's setting (its tools/ps5/build_game.py); M1.5 measured the console at it (DESIGN.md section 2)
# param.json attribute3: 0x40 lets the title ask VideoOut for 119.88 Hz. The runtime asks only with controls.ini [display] refresh_rate
# = 120 (the Settings screen's Refresh Rate, runtime/src/gfx/platform_ps5.cpp); otherwise the output stays at 59.94 Hz. The console
# reads it when the title is installed, so a change of it needs the title registered again (docs/ps5/DESIGN.md section 3).
ATTRIBUTE3 = 0x40
# param.json attribute: 0x20000000 declares HDR (the bit retail titles with HDR set). The system then keeps sending HDR to a TV that takes it
# while the title runs, if its own HDR setting allows; the title's WSI offers HDR10 only then and the runtime's [hdr] mode auto follows it
# (runtime/src/gfx/platform_ps5.cpp window_hdr). On an SDR TV the output stays SDR. Read at install, like attribute3.
ATTRIBUTE = 0x20000000
TITLECTL_PORT = 9032              # not Pit Stop's 9031, so the two launchers never answer for each other
TITLE = HERE / "title"
# The same icon and param.json for both titles, so going from M0 to M1.5 replaces eboot.bin only and ShadowMountPlus's
# registered copy of sce_sys (under /user/app, which we never write) stays right.
ICON_COLORS = ((20, 40, 160), (20, 160, 170))

PS5_CFLAGS = ["-target", "x86_64-sie-ps5", "-fvisibility-nodllstorageclass=default", "-fno-stack-protector",
              "-fno-plt", "-femulated-tls", "-fdenormal-fp-math=ieee", "-march=znver2", "-fPIC", "-O2", "-std=c11",
              "-Wall", "-Wextra", "-Werror", "-ffunction-sections", "-fdata-sections"]
# The player builder's flags for generated C (Pit Stop prepare_ps5.py GEN_FLAGS, target and CPU as in its compile step).
ZIG_CFLAGS = ["-target", "x86_64-freebsd", "-mcpu=znver2", "-fPIC", "-O2", "-fno-strict-aliasing",
              "-ffunction-sections", "-fdata-sections", "-fvisibility=hidden", "-ffreestanding", "-fno-stack-protector",
              "-Wall", "-Wextra", "-Werror"]


def run(cmd: list, env: dict = None) -> None:
    r = subprocess.run([str(c) for c in cmd], capture_output=True, text=True, env=env)
    if r.returncode:
        sys.exit(f"build_titles: failed: {' '.join(str(c) for c in cmd)[:400]}\n{(r.stdout + r.stderr)[-3000:]}")


def fnv1a(data: bytes) -> int:
    h = 2166136261
    for b in data:
        h = ((h ^ b) * 16777619) & 0xFFFFFFFF
    return h


def png(width: int, height: int, top: tuple, bottom: tuple) -> bytes:
    """A vertical two-colour gradient PNG, the title's home-screen icon."""
    rows = bytearray()
    for y in range(height):
        t = y / (height - 1)
        px = bytes(int(a + (b - a) * t) for a, b in zip(top, bottom))
        rows += b"\x00" + px * width
    def chunk(kind: bytes, data: bytes) -> bytes:
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF)
    ihdr = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(bytes(rows), 9)) + \
        chunk(b"IEND", b"")


class Toolchain:
    def __init__(self, work: Path):
        self.work = work
        self.bundle = work / "bundle"
        meta = json.loads((self.bundle / "toolchain.json").read_text())
        self.zig = Path(meta["zig"])
        self.llvm = Path(meta["llvm_bin"])
        self.sdk = Path(meta["sdk"])
        self.env = {**os.environ, "ZIG_LIB_DIR": str(self.zig.parent / "lib"),
                    "ZIG_GLOBAL_CACHE_DIR": str(work / "build/zig-cache"),
                    "ZIG_LOCAL_CACHE_DIR": str(work / "build/zig-cache")}

    def cc_ps5(self, src: Path, obj: Path, defines: list = ()) -> Path:
        run([self.llvm / "clang", *PS5_CFLAGS, "-isysroot", self.sdk, "-isystem", self.sdk / "target/include",
             "-isystem", self.bundle / "include", f"-I{TITLE}", *(f"-D{d}" for d in defines), "-c", src, "-o", obj])
        return obj

    def cc_zig(self, src: Path, obj: Path) -> Path:
        run([self.zig, "cc", *ZIG_CFLAGS, "-c", src, "-o", obj], env=self.env)
        return obj


def build_title(tc: Toolchain, name: str, sources: list, zig_sources: list, defines: list, title_name: str,
                icon_colors: tuple) -> Path:
    obj_dir = tc.work / "build" / name
    if obj_dir.exists():
        shutil.rmtree(obj_dir)
    obj_dir.mkdir(parents=True)
    objs = [tc.cc_ps5(TITLE / s, obj_dir / (Path(s).stem + ".o"), defines) for s in sources]
    objs += [tc.cc_zig(TITLE / s, obj_dir / (Path(s).stem + ".zig.o")) for s in zig_sources]
    icon = obj_dir / "icon0.png"
    icon.write_bytes(png(512, 512, *icon_colors))
    out = tc.work / "dist" / name / TITLE_ID
    info = ps5_link.link_title(tc.bundle, tc.zig, objs, obj_dir, out, title_id=TITLE_ID,
                               content_suffix=CONTENT_SUFFIX, title_name=title_name, flexible_mib=FLEXIBLE_MIB,
                               icon=icon, attribute3=ATTRIBUTE3, attribute=ATTRIBUTE)
    (obj_dir / "imports.txt").write_text("\n".join(info["imports"]) + "\n")
    print(f"build_titles: {name}: {out} ({(out / 'eboot.bin').stat().st_size} bytes eboot, "
          f"{len(info['imports'])} imports)")
    return out


def build_titlectl(tc: Toolchain) -> Path:
    out = tc.work / "dist/titlectl/titlectl.elf"
    out.parent.mkdir(parents=True, exist_ok=True)
    env = {**os.environ, "LLVM_CONFIG": str(tc.llvm / "llvm-config")}
    run([tc.sdk / "bin/prospero-clang", "-Wall", "-Wextra", "-Werror", "-O2",
         f"-DTITLECTL_ONLY_TITLE=\"{TITLE_ID}\"", f"-DTITLECTL_PORT={TITLECTL_PORT}",
         "-Wl,--build-id=sha1",   # a content hash, not lld's random UUID: the same source gives the same ELF
         "-o", out, HERE / "titlectl.c", "-lSceSystemService", "-lSceUserService"], env=env)
    print(f"build_titles: titlectl: {out} ({out.stat().st_size} bytes)")
    return out


def write_sums(dist: Path) -> None:
    lines = []
    for p in sorted(dist.rglob("*")):
        if p.is_file() and p.name != "SHA256SUMS":
            lines.append(f"{ps5_link.sha256(p)}  {p.relative_to(dist).as_posix()}")
    (dist / "SHA256SUMS").write_text("\n".join(lines) + "\n")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--work", type=Path, default=Path(os.environ.get("RECOMPIA_PS5_TOOLCHAIN", DEFAULT_WORK)))
    ap.add_argument("--only", choices=("m0-smoke", "m15-probe", "m15b-lazy", "m3-paths", "titlectl"))
    ap.add_argument("--churn-rate", type=int, default=0,
                    help="M1's measured write-watch arms a frame, timed as a fourth churn rate (1-4096)")
    a = ap.parse_args()
    tc = Toolchain(a.work.resolve())
    common = ["title_common.c", "vk_base.c"]
    title_id = [f'TITLE_ID="{TITLE_ID}"']
    try:
        if a.only in (None, "m0-smoke"):
            check = fnv1a(b"recompia-ps5 M0")
            build_title(tc, "m0-smoke", ["smoke_main.c", *common], ["smoke_pattern.c"],
                        [f"SMOKE_CHECK_EXPECTED={check:#x}u", *title_id], "Recompia PS5 Test", ICON_COLORS)
        if a.only in (None, "m15-probe"):
            if not 0 <= a.churn_rate <= 4096:
                ap.error("--churn-rate must be 0-4096")
            build_title(tc, "m15-probe", ["probe_main.c", *common], [],
                        [f"PROBE_CHURN_RATE={a.churn_rate}u", *title_id], "Recompia PS5 Test", ICON_COLORS)
        if a.only in (None, "m15b-lazy"):
            build_title(tc, "m15b-lazy", ["lazy_main.c", *common], [], title_id, "Recompia PS5 Test", ICON_COLORS)
        if a.only in (None, "m3-paths"):
            build_title(tc, "m3-paths", ["paths_main.c", "title_common.c"], [], [], "Recompia PS5 Test", ICON_COLORS)
        if a.only in (None, "titlectl"):
            build_titlectl(tc)
    except ps5_link.LinkError as e:
        print(f"build_titles: link failed: {e}", file=sys.stderr)
        return 1
    write_sums(tc.work / "dist")
    return 0


if __name__ == "__main__":
    sys.exit(main())
