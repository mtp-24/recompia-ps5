#!/usr/bin/env python3
"""Build the Recompia runtime (nxrt) for the PS5 and link its game-free title (runtime/apps/ps5_scene.cpp, M2a in docs/ps5/DESIGN.md).

  1. CMake configures runtime/ with runtime/cmake/ps5_toolchain.cmake (the NXRT_PS5 platform) and builds the nxrt_ps5_scene target.
     The toolchain makes an executable's link step write a link manifest (its objects and libraries, in order) instead of linking.
  2. The manifest is linked into a signed eboot.bin with ps5_link.py, as the gate titles are (build_titles.py), under the same title
     ID, name, icon and param.json, so sce_sys/ matches dist/m0-smoke and only eboot.bin changes on the console.

Output, outside git:
  <work>/build/runtime/                 the CMake build
  <work>/dist/m2a-scene/<TITLE_ID>/     the title folder
  <work>/dist/m2a-scene.sums            SHA-256 of every file in it

Run tools/ps5/setup_toolchain.py first. Usage: python3 -I tools/ps5/build_runtime.py [--work DIR] [--deps DIR] [--jobs N] [--fresh]
"""

from __future__ import annotations

import argparse
import filecmp
import os
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import build_titles  # noqa: E402
import ps5_link  # noqa: E402
from setup_toolchain import DEFAULT_WORK  # noqa: E402

ROOT = HERE.parents[1]
RUNTIME = ROOT / "runtime"
TARGET = "nxrt_ps5_scene"
NAME = "m2a-scene"
# Libraries a manifest may name with -l: the console's libc has them (libm, libdl and libpthread are parts of it on FreeBSD).
LIBC_PARTS = {"-lm", "-ldl", "-lpthread", "-lrt"}
# The final link of every runtime title:
#   --no-dependent-libraries  the Windows sources name import libraries with #pragma comment(lib, ...), which clang turns into ELF
#                             .deplibs entries that lld tries to resolve; they mean nothing here (as on Android);
#   --wrap=main               the startup code's call to main() reaches runtime/src/os/os_ps5_title.cpp's __wrap_main, which runs
#                             main() on a thread with a large stack (the console's main thread has 2 MiB);
#   --wrap=<path call>        the libc path calls the runtime makes resolve a relative path against the working directory the shim
#                             keeps when the sandbox refuses chdir (runtime/src/os/os_ps5_paths.cpp, which defines each __wrap_<call>).
#   --wrap=<buffer call>      the libc calls that hand the kernel a buffer back it first when guest memory is backed as it is touched
#                             (runtime/src/os/os_ps5_io.cpp: the kernel fails such a call on an unbacked page instead of faulting it in).
PATH_CALLS = ("open", "fopen", "freopen", "stat", "lstat", "chmod", "truncate", "utimes", "mkdir", "rmdir", "unlink", "remove", "rename",
              "access", "opendir", "realpath", "chdir", "getcwd", "openat", "unlinkat", "fchmodat", "utimensat", "statvfs", "readlink",
              "symlink", "link", "mkstemp")
IO_CALLS = ("read", "write", "pread", "pwrite", "recv", "recvfrom", "send", "sendto", "fread", "fwrite")
# Buffer calls with no wrap: a title that imports one would hand the kernel guest memory os_ps5_io.cpp never backed. The link refuses them.
UNWRAPPED_IO = ("readv", "writev", "preadv", "pwritev", "recvmsg", "sendmsg")
LD_FLAGS = ("--no-dependent-libraries", "--wrap=main", *(f"--wrap={n}" for n in (*PATH_CALLS, *IO_CALLS)))
# The libc stand-ins of runtime/src/os/os_ps5_libc.cpp and the path wraps: kept out of the dynamic symbol table (the system libraries'
# stubs name the stand-ins and some wrapped calls, so the linker would export them, and ps5-native-tool converts no title that exports
# anything). A version script must name defined symbols.
LOCAL_SYMS = ("fnmatch", "pathconf", *(f"__wrap_{n}" for n in (*PATH_CALLS, *IO_CALLS)))
# What the relocatable link keeps besides main and catchReturnFromMain: __wrap_main (only the startup code, linked after it, calls it) and
# LOCAL_SYMS, which must stay defined (libc++, linked after it too, calls pathconf; the wrapped calls reach their wraps only in the final
# link).
ROOTS = ("__wrap_main", *LOCAL_SYMS)


def run(cmd: list, log: Path, env: dict = None) -> None:
    with log.open("w") as f:
        r = subprocess.run([str(c) for c in cmd], stdout=f, stderr=subprocess.STDOUT, env=env)
    if r.returncode:
        tail = log.read_text(errors="replace")[-3000:]
        sys.exit(f"build_runtime: failed: {' '.join(str(c) for c in cmd)[:300]}\n(log: {log})\n{tail}")


def read_manifest(build: Path, target: str) -> list:
    """The objects and libraries the link of `target` takes, as paths (absolute), in the manifest's order."""
    words = (build / target).read_text().split()
    out = []
    for w in words:
        if w.startswith("-l"):
            if w not in LIBC_PARTS:
                sys.exit(f"build_runtime: the link asks for {w}, which the PS5 link does not provide")
            continue
        if w.startswith("-"):
            sys.exit(f"build_runtime: unexpected link flag {w} in the manifest")
        p = Path(w) if Path(w).is_absolute() else build / w
        if not p.is_file():
            sys.exit(f"build_runtime: the manifest names {p}, which does not exist")
        out.append(p)
    return out


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--work", type=Path, default=Path(os.environ.get("RECOMPIA_PS5_TOOLCHAIN", DEFAULT_WORK)))
    ap.add_argument("--deps", type=Path, help="NXRT_DEPS_DIR: where the runtime's pinned third-party archives are cached")
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 4)
    ap.add_argument("--fresh", action="store_true", help="configure the CMake build from scratch")
    a = ap.parse_args()
    work = a.work.resolve()
    tc = build_titles.Toolchain(work)
    build = work / "build" / "runtime"
    logs = work / "build" / "logs"
    logs.mkdir(parents=True, exist_ok=True)

    if a.fresh and build.exists():
        shutil.rmtree(build)
    env = {**os.environ, "RECOMPIA_PS5_TOOLCHAIN": str(work)}
    if not (build / "CMakeCache.txt").is_file():
        cfg = ["cmake", "-S", RUNTIME, "-B", build, "-G", "Ninja", f"-DCMAKE_TOOLCHAIN_FILE={RUNTIME / 'cmake/ps5_toolchain.cmake'}",
               "-DCMAKE_BUILD_TYPE=Release", f"-DRECOMPIA_PS5_TOOLCHAIN={work}", "-DNXRT_BUILD_GAMES=OFF", "-DNXRT_TESTTOOLS=OFF"]
        if a.deps:
            cfg.append(f"-DNXRT_DEPS_DIR={a.deps.resolve()}")
        run(cfg, logs / "runtime-configure.log", env)
    run(["cmake", "--build", build, "--target", TARGET, "-j", str(a.jobs)], logs / "runtime-build.log", env)

    out = link_manifest(tc, build, TARGET, NAME)
    return 0 if out else 1


def link_manifest(tc, build: Path, target: str, name: str, *, legal: Path = None) -> Path:
    """Links the manifest of `target` in the CMake build `build` into the title folder <work>/dist/<name>/<TITLE_ID> with the gate
    titles' title ID, name, icon and param.json, and writes <work>/dist/<name>.sums. `legal`: the title's LEGAL.txt (ps5_link's
    default otherwise: the test titles' notice). Returns the title folder, or None when the link or the sce_sys check fails."""
    work = tc.work
    inputs = read_manifest(build, target)
    objects = [p for p in inputs if p.suffix == ".o"]
    archives = [p for p in inputs if p.suffix == ".a"]
    obj_dir = work / "build" / name
    if obj_dir.exists():
        shutil.rmtree(obj_dir)
    obj_dir.mkdir(parents=True)
    local_map = obj_dir / "runtime-local.map"
    local_map.write_text("{\n    local:\n" + "".join(f"        {n};\n" for n in LOCAL_SYMS) + "};\n")
    icon = obj_dir / "icon0.png"
    icon.write_bytes(build_titles.png(512, 512, *build_titles.ICON_COLORS))
    out = work / "dist" / name / build_titles.TITLE_ID
    # The libraries refer to each other both ways (nxrt and nxrt_gfx, the game layer and the lifted modules): one group.
    link_inputs = [*objects, "--start-group", *archives, "--end-group"]
    try:
        info = ps5_link.link_title(tc.bundle, tc.zig, link_inputs, obj_dir, out, title_id=build_titles.TITLE_ID,
                                   content_suffix=build_titles.CONTENT_SUFFIX, title_name="Recompia PS5 Test",
                                   flexible_mib=build_titles.FLEXIBLE_MIB, icon=icon,
                                   ld_flags=(*LD_FLAGS, "--version-script", str(local_map)), roots=ROOTS, legal=legal,
                                   attribute3=build_titles.ATTRIBUTE3, attribute=build_titles.ATTRIBUTE)
    except ps5_link.LinkError as e:
        print(f"build_runtime: {name}: link failed: {e}", file=sys.stderr)
        return None
    (obj_dir / "imports.txt").write_text("\n".join(info["imports"]) + "\n")
    # The wraps of these calls go to the platform layer and never to the real call: an import left means a wrap did not bind, and the
    # title would reach libc's faulting getcwd or the refused realpath and access.
    unbound = sorted(set(info["imports"]) & {"getcwd", "realpath", "access", "opendir"})
    if unbound:
        print(f"build_runtime: {name}: still imported, so a path wrap did not bind: {', '.join(unbound)}", file=sys.stderr)
        return None
    unwrapped = sorted(set(info["imports"]) & set(UNWRAPPED_IO))
    if unwrapped:
        print(f"build_runtime: {name}: imports buffer calls with no wrap (runtime/src/os/os_ps5_io.cpp): {', '.join(unwrapped)}",
              file=sys.stderr)
        return None
    # The runtime's own licence and its third-party notices travel with the title (the title as a whole is GPL-3.0-or-later).
    (out / "licenses/nxrt").mkdir(parents=True)
    for f in (RUNTIME / "LICENSE", RUNTIME / "THIRD_PARTY_NOTICES.md"):
        shutil.copy2(f, out / "licenses/nxrt" / f.name)

    smoke = work / "dist/m0-smoke" / build_titles.TITLE_ID / "sce_sys"
    same = smoke.is_dir() and not filecmp.dircmp(smoke, out / "sce_sys").diff_files and \
        sorted(p.name for p in smoke.iterdir()) == sorted(p.name for p in (out / "sce_sys").iterdir())
    sums = [f"{ps5_link.sha256(p)}  {p.relative_to(out.parent).as_posix()}" for p in sorted(out.rglob("*")) if p.is_file()]
    (work / "dist" / f"{name}.sums").write_text("\n".join(sums) + "\n")
    eboot = out / "eboot.bin"
    print(f"build_runtime: {name}: {out} ({eboot.stat().st_size} bytes eboot, {len(info['imports'])} imports); "
          f"sce_sys {'matches' if same else 'DIFFERS FROM'} dist/m0-smoke")
    return out if same else None


if __name__ == "__main__":
    sys.exit(main())
