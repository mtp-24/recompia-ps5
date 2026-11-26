#!/usr/bin/env python3
"""Assemble the PS5 title toolchain with no PS5 SDK installed, on macOS (arm64) or Linux (x86-64 or arm64; on Windows, inside
WSL2). The hosts are the ones PINS has a zig for; every other part is built here or is the same file on every host.

Why: the PS5 port builds its titles the way Mario Kart World: Pit Stop's player builder does (zig, a prebuilt
`ps5-bundle/` of link inputs, `ps5-native-tool` to convert and fake-sign the eboot), but Pit Stop ships that bundle for
Linux and Windows only. This script rebuilds the bundle here, from source wherever the source is published, and checks
every download and every prebuilt part by SHA-256.

What comes from where (all written to <work>/bundle/PROVENANCE.json):
  from source here   ps5-native-tool, libc-builder and sce_module/libc.prx (PS5_Vulkan tooling/native; the rebuilt
                     libc.prx must be byte-identical to the recorded digest), lib/app_crt.o and the libSceAgc*.so link
                     stubs (PS5_Vulkan), lib/libps5platform.a (PS5_PayloadSDK fork, platform/), zlib for the host tool,
                     lib/libvulkan_radeon.ps5.a (RADV: PS5_Mesa from Pit Stop's src-radv archive with tools/ps5/radv/*.patch,
                     build_radv.py)
  prebuilt, pinned   payload SDK v0.42 release zip (crt, libc, libc++/libc++abi/libunwind, the SCE stub .so files):
                     upstream's own binaries, which every Pit Stop and PS5_Vulkan title was validated with; Pit Stop's
                     bundle carries the same files byte for byte (checked below)
                     libclang_rt.builtins-x86_64.a: only in Pit Stop's ps5-0.2.1 Linux builder
                     zig 0.17.1 (ziglang.org), the linker and the `zig cc -target x86_64-freebsd` compiler
  needs on PATH      an LLVM clang with the x86_64-sie-ps5 target and llvm-ar (Homebrew `llvm`, the
                     `llvm-N` and `clang-N` packages on Linux, or pass --llvm-bin),
                     a host C/C++ compiler (cc/c++), tar, patch, unzip, rev (the SDK's compiler wrappers), zstd on Linux;
                     for RADV meson, ninja, bison, flex, glslangValidator, python3 and a running docker

Downloads go to <work>/dl/<name>/ and each archive is unpacked into its own new folder <work>/x/<name>/. Every archive is
checked against its SHA-256 pin before it is unpacked. What runs from them: zig (its release), the payload SDK's
compiler wrappers (bin/prospero-*, shell scripts that call the LLVM named here; used for titlectl), and the host
compiler on PS5_Vulkan's and zlib's sources, and for RADV: meson, ninja and Mesa's build scripts on this machine, and
mesa_clc and vtn_bindgen2 in a container (build_radv.py). libc++ and the stubs are only linked.

Usage: python3 -I tools/ps5/setup_toolchain.py [--work DIR] [--llvm-bin DIR] [--offline]

Parts adapted from Pit Stop (exploitizm/mkw-pit-stop, MIT; tools/ps5/release_ps5.py stage_ps5_bundle and
PS5_Vulkan's tools/rebuild-libc.sh, GPL-3.0-or-later, whose steps are re-implemented here): see tools/ps5/licenses/.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import platform
import shutil
import subprocess
import sys
import tarfile
import urllib.request
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(HERE))
import build_radv  # noqa: E402
DEFAULT_WORK = ROOT.parent / "recompia-ps5-work" / "toolchain"

PITSTOP = "https://github.com/exploitizm/mkw-pit-stop/releases/download/ps5-0.2.1/"
# name: (url, sha256). Pit Stop's digests are its release's SHA256SUMS; zig's are ziglang.org's index.json.
PINS = {
    "zig-aarch64-macos": ("https://ziglang.org/download/0.17.1/zig-aarch64-macos-0.17.1.tar.xz",
                          "75f1bc7a1e9852f17ec9a0c1895f767c4ec56d46bc8a834920eece1d0359dd8d"),
    "zig-x86_64-linux": ("https://ziglang.org/download/0.17.1/zig-x86_64-linux-0.17.1.tar.xz",
                         "3581863e3cbcfd0fce0efc682ce7e9e93da96668a977791d356a26d2a7e9b17a"),
    "zig-aarch64-linux": ("https://ziglang.org/download/0.17.1/zig-aarch64-linux-0.17.1.tar.xz",
                          "a1546d5646eb184437918d6635ca6b762a0e889eac09cef720ee7a1ed3fe7795"),
    "payload-sdk-v0.42": ("https://github.com/ps5-payload-dev/sdk/releases/download/v0.42/ps5-payload-sdk.zip",
                          "8cfbc7cd5811e719eb4f0c47eea668d3dc7b40bc8ab11c4a5031d40c23ec02da"),
    "zlib-1.3.2": ("https://zlib.net/fossils/zlib-1.3.2.tar.gz",
                   "bb329a0a2cd0274d05519d61c667c062e06990d72e125ee2dfa8de64f0119d16"),
    "src-platform": (PITSTOP + "platform-611893fc25ef.tar.gz",
                     "feb553507e42b69cb02f5765ab9fe771a58601de06b36927da74a4d187a066b1"),
    "src-ps5-vulkan": (PITSTOP + "ps5-vulkan-7f492b4c6f67.tar.gz",
                       "10cc0386e203e054d98e7130ae1f04e9b1cc301627abdc561f8f539cfffb81cc"),
    "src-radv": (PITSTOP + "radv-0f86253f674c.tar.gz",
                 "3b56384d963de71ee3f57927038d53e1235c3244d67460c9824ee297f6677cdc"),
    "pitstop-builder-linux": (PITSTOP + "mkw-pit-stop-0.2.1-ps5-builder-linux-x86_64.tar.zst",
                              "e919755b1ce2147c9d4c0caf6841c388019553df534d54c3b299ed43be4b540b"),
}

LIBC_RAW_SHA = "8ee6e124993e1af26420cb455890fd002f5d6c7e78883c860ce45734e7d002bb"     # rebuild-libc.sh expected_raw
LIBC_SIGNED_SHA = "e6ff45d16adf687855cc3b33b0c8a4132b6504360b221e0a34c7e99fb3ba0036"  # runtime/libc.prx.sha256

ZLIB_SOURCES = ["adler32.c", "compress.c", "crc32.c", "deflate.c", "gzclose.c", "gzlib.c", "gzread.c", "gzwrite.c",
                "infback.c", "inffast.c", "inflate.c", "inftrees.c", "trees.c", "uncompr.c", "zutil.c"]
NATIVE_TOOL_SOURCES = ["native_app_builder.cpp", "self_container.cpp", "elf_object.cpp", "sce_module_writer.cpp"]
# The flags the fork's prospero-clang gives a title's objects (host/bin/prospero-clang; Pit Stop release_ps5.py base_ps5).
PS5_CFLAGS = ["-target", "x86_64-sie-ps5", "-fvisibility-nodllstorageclass=default", "-fno-stack-protector",
              "-fno-plt", "-femulated-tls", "-fdenormal-fp-math=ieee"]


class Failed(Exception):
    pass


def sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def log(msg: str) -> None:
    print(f"setup_toolchain: {msg}", file=sys.stderr, flush=True)


def run(cmd: list, log_to: Path | None = None, **kw) -> None:
    """Runs cmd; a failure raises Failed with the end of its output. log_to also keeps the whole output in that file."""
    r = subprocess.run([str(c) for c in cmd], capture_output=True, text=True, **kw)
    if log_to:
        log_to.write_text(r.stdout + r.stderr)
    if r.returncode:
        raise Failed(f"command failed ({r.returncode}): {' '.join(str(c) for c in cmd)[:300]}\n"
                     f"{(r.stdout + r.stderr).strip()[-1500:]}")


# ---- downloads and archives

def fetch(work: Path, name: str, offline: bool) -> Path:
    url, want = PINS[name]
    if not want:
        raise Failed(f"{name} has no pinned SHA-256 yet: add it to PINS before using it")
    return fetch_url(url, want, work / "dl" / name / url.rsplit("/", 1)[1], offline)


def fetch_url(url: str, want: str, dest: Path, offline: bool) -> Path:
    """dest, downloaded from url unless it is there already; either way its SHA-256 must be `want`."""
    if dest.is_file() and sha256(dest) == want:
        return dest
    if offline:
        raise Failed(f"{dest} is missing or does not match its pin, and --offline was given")
    dest.parent.mkdir(parents=True, exist_ok=True)
    part = dest.with_name(dest.name + ".part")
    log(f"downloading {url}")
    with urllib.request.urlopen(url, timeout=120) as r, part.open("wb") as f:   # noqa: S310 (pinned https URLs)
        shutil.copyfileobj(r, f, 1 << 20)
    got = sha256(part)
    if got != want:
        part.unlink()
        raise Failed(f"{url}: SHA-256 {got} does not match the pin {want}")
    part.replace(dest)
    return dest


def check_zip(archive: Path) -> None:
    """Refuse zip members with absolute paths or '..', and symlinks (zip symlinks are not expected in the SDK)."""
    import zipfile
    with zipfile.ZipFile(archive) as z:
        for info in z.infolist():
            name = info.filename
            if name.startswith("/") or ".." in Path(name).parts:
                raise Failed(f"{archive.name}: unsafe member path {name!r}")
            mode = (info.external_attr >> 16) & 0o170000
            if mode == 0o120000:
                target = z.read(info).decode("utf-8", "replace")
                resolved = os.path.normpath(os.path.join(os.path.dirname(name), target))
                if target.startswith("/") or resolved == ".." or resolved.startswith("../"):
                    raise Failed(f"{archive.name}: symlink leaving the tree: {name} -> {target}")


def check_members(archive: Path) -> None:
    """Refuse archives whose members leave the extraction folder (absolute paths, '..', links pointing out)."""
    r = subprocess.run(["tar", "-tvf", str(archive)], capture_output=True, text=True)
    if r.returncode:
        raise Failed(f"cannot list {archive}: {r.stderr.strip()[-300:]}")
    names = subprocess.run(["tar", "-tf", str(archive)], capture_output=True, text=True, check=True).stdout.splitlines()
    for n in names:
        if n.startswith("/") or ".." in Path(n).parts:
            raise Failed(f"{archive.name}: unsafe member path {n!r}")
    for line in r.stdout.splitlines():   # hard links name another member: it must not leave the tree either
        if " link to " in line:
            target = line.split(" link to ", 1)[1]
            if target.startswith("/") or ".." in Path(target).parts:
                raise Failed(f"{archive.name}: hard link leaving the tree: {line[-200:]}")
    links = [line for line in r.stdout.splitlines() if line.startswith("l") and " -> " in line]
    for line in links:   # a symlink: its target, taken from the link's folder, must stay inside the archive's tree
        target = line.split(" -> ", 1)[1]
        member = next((n for n in names if line.split(" -> ", 1)[0].endswith(" " + n)), None)
        if member is None:
            raise Failed(f"{archive.name}: cannot match symlink line {line[-200:]!r}")
        resolved = os.path.normpath(os.path.join(os.path.dirname(member), target))
        if target.startswith("/") or resolved == ".." or resolved.startswith("../"):
            raise Failed(f"{archive.name}: symlink leaving the tree: {member} -> {target}")


def unpack(work: Path, name: str, archive: Path) -> Path:
    """Unpack archive into its own new folder <work>/x/<name>/, once per archive digest."""
    dest = work / "x" / name
    stamp = dest / ".unpacked-sha256"
    want = sha256(archive)
    if stamp.is_file() and stamp.read_text().strip() == want:
        return dest
    if dest.exists():
        shutil.rmtree(dest)
    dest.mkdir(parents=True)
    if archive.suffix == ".zip":
        check_zip(archive)
        run(["unzip", "-q", archive, "-d", dest])
    else:
        check_members(archive)
        run(["tar", "-xf", archive, "-C", dest])
    stamp.write_text(want + "\n")
    return dest


def only_child(folder: Path) -> Path:
    kids = [p for p in folder.iterdir() if not p.name.startswith(".")]
    if len(kids) != 1 or not kids[0].is_dir():
        raise Failed(f"{folder}: expected one top folder, found {[k.name for k in kids]}")
    return kids[0]


# ---- host tools

def find_llvm(llvm_bin: str | None) -> Path:
    cands = [Path(llvm_bin)] if llvm_bin else []
    for env in ("PS5_LLVM_BIN",):
        if os.environ.get(env):
            cands.append(Path(os.environ[env]))
    cands += [Path("/opt/homebrew/opt/llvm/bin"), Path("/usr/local/opt/llvm/bin")]
    for v in range(30, 17, -1):   # Debian and Ubuntu's llvm-N packages, newest first
        cands.append(Path(f"/usr/lib/llvm-{v}/bin"))
    on_path = shutil.which("clang")   # another distribution's clang (Fedora, Arch: /usr/bin)
    if on_path:
        cands.append(Path(on_path).resolve().parent)
    for c in cands:
        if (c / "clang").is_file() and (c / "llvm-ar").is_file():
            r = subprocess.run([str(c / "clang"), "-target", "x86_64-sie-ps5", "-x", "c", "-c", "-o", os.devnull,
                                "-"], input="int x;", capture_output=True, text=True)
            if r.returncode == 0:
                return c
    raise Failed("no LLVM clang with the x86_64-sie-ps5 target and llvm-ar found: install Homebrew llvm (macOS) or the "
                 "llvm-N and clang-N packages (Linux), or pass --llvm-bin")


def check_host_commands() -> None:
    """The host programs the steps below run, named up front: a minimal Linux leaves out some (rev is in bsdextrautils)."""
    need = ["cc", "c++", "tar", "patch", "unzip", "rev", "meson", "ninja", "bison", "flex", "glslangValidator"]   # the last 5: RADV
    if platform.system() == "Linux":
        need.append("zstd")   # GNU tar unpacks Pit Stop's .tar.zst through the zstd program (macOS's bsdtar reads it itself)
    missing = [c for c in need if shutil.which(c) is None]
    if missing:
        raise Failed(f"not found on PATH: {', '.join(missing)} (docs/ps5/PLAYERS.md lists the packages for each system)")


def zig_for_host(work: Path, offline: bool) -> Path:
    machine = platform.machine().lower()
    system = platform.system()
    if system == "Darwin" and machine in ("arm64", "aarch64"):
        name = "zig-aarch64-macos"
    elif system == "Linux" and machine in ("x86_64", "amd64"):
        name = "zig-x86_64-linux"
    elif system == "Linux" and machine in ("arm64", "aarch64"):
        name = "zig-aarch64-linux"
    else:
        raise Failed(f"no pinned zig for {system} {machine}")
    top = only_child(unpack(work, name, fetch(work, name, offline)))
    zig = top / "zig"
    if not zig.is_file() or not (top / "lib/std/std.zig").is_file():
        raise Failed(f"{top} does not look like a zig release")
    return zig


# ---- the SDK: upstream v0.42 binaries with the fork's headers, wrappers and platform layer (platform/tools/setup-sdk.sh)

def build_sdk(work: Path, llvm: Path, sdk_zip_dir: Path, fork: Path) -> Path:
    stage = work / "build" / "sdk"
    stamp = stage / ".ps5-sdk-revision"
    revision = "611893fc25ef3e138f5bc2c90d829d8b58174cd2"
    lib = stage / "target/lib/libps5platform.a"
    if stamp.is_file() and stamp.read_text().strip() == revision and lib.is_file():
        return stage
    if stage.exists():
        shutil.rmtree(stage)
    shutil.copytree(sdk_zip_dir / "ps5-payload-sdk", stage, symlinks=True)
    common = stage / "target/include_common"
    if common.is_dir() and not common.is_symlink() and not any(common.iterdir()):
        common.rmdir()
    for w in ("prospero-clang", "prospero-clang++"):
        shutil.copy2(fork / "host/bin" / w, stage / "bin" / w)
        (stage / "bin" / w).chmod(0o755)
    inc = stage / "target/include"
    shutil.copytree(fork / "include/freebsd", inc, dirs_exist_ok=True)
    shutil.copytree(fork / "include/khronos", inc, dirs_exist_ok=True)
    shutil.copytree(fork / "include/ps5", inc / "ps5", dirs_exist_ok=True)
    (stage / "target/user/homebrew/include").mkdir(parents=True, exist_ok=True)
    if not common.exists():
        common.symlink_to("user/homebrew/include")

    # platform/Makefile, re-implemented: GNU make 3.81 (macOS) matches its pattern rules differently.
    src = fork / "platform"
    objdir = work / "build" / "platform-obj"
    if objdir.exists():
        shutil.rmtree(objdir)
    objdir.mkdir(parents=True)
    base = [str(llvm / "clang"), "-target", "x86_64-sie-ps5", "-fPIC", "-fno-plt", "-fno-stack-protector",
            "-femulated-tls", "-fvisibility-nodllstorageclass=default", "-isystem", str(fork / "include/freebsd"),
            f"-I{src / 'include'}", "-std=c11", "-O2"]
    objs = []
    for c in sorted((src / "src").glob("*.c")):
        o = objdir / (c.stem + ".o")
        run([*base, "-Wall", "-Wextra", "-Werror", "-c", c, "-o", o])
        objs.append(o)
    for c in sorted((src / "src/regex").glob("*.c")):
        o = objdir / ("regex_" + c.stem + ".o")
        run([*base, "-w", "-c", c, "-o", o])
        objs.append(o)
    o = objdir / "dlmalloc_mspace.o"
    run([*base, "-w", "-c", src / "src/dlmalloc/mspace.c", "-o", o])
    objs.append(o)
    lib.unlink(missing_ok=True)
    run([llvm / "llvm-ar", "-rsc", lib, *objs])
    (inc / "ps5platform").mkdir(exist_ok=True)
    for h in (src / "include/ps5platform").glob("*.h"):
        shutil.copy2(h, inc / "ps5platform" / h.name)
    stamp.write_text(revision + "\n")
    return stage


# ---- host tools: zlib, ps5-native-tool, libc-builder and the reproduced libc.prx

def build_host_tools(work: Path, zlib_dir: Path, vulkan: Path) -> tuple[Path, Path]:
    out = work / "build" / "host"
    tool = out / "ps5-native-tool"
    libc = out / "libc.prx"
    if tool.is_file() and libc.is_file() and sha256(libc) == LIBC_SIGNED_SHA:
        return tool, libc
    if out.exists():
        shutil.rmtree(out)
    (out / "zlib").mkdir(parents=True)
    cc = os.environ.get("CC", "cc")
    cxx = os.environ.get("CXX", "c++")
    zobjs = []
    for name in ZLIB_SOURCES:
        o = out / "zlib" / (name[:-2] + ".o")
        run([cc, "-O2", "-DHAVE_UNISTD_H", "-DHAVE_STDARG_H", f"-I{zlib_dir}", "-c", zlib_dir / name, "-o", o])
        zobjs.append(o)
    libz = out / "zlib/libz.a"
    run(["ar", "rcs", libz, *zobjs])
    native = vulkan / "tooling/native"
    run([cxx, "-std=c++20", "-O2", "-Wall", "-Wextra", native / "libc_builder.cpp", "-o", out / "libc-builder"])
    run([cxx, "-std=c++20", "-O2", "-Wall", "-Wextra", f"-I{zlib_dir}",
         *(native / s for s in NATIVE_TOOL_SOURCES), libz, "-o", tool])

    # tools/rebuild-libc.sh: build twice, compare, check both digests, sign twice, compare.
    for copy in ("a", "b"):
        run([out / "libc-builder", native / "runtime/api-surface.txt", native / "runtime/imports.txt",
             out / f"libc-{copy}.raw.elf"])
    if (out / "libc-a.raw.elf").read_bytes() != (out / "libc-b.raw.elf").read_bytes():
        raise Failed("libc-builder is not deterministic")
    if sha256(out / "libc-a.raw.elf") != LIBC_RAW_SHA:
        raise Failed(f"rebuilt raw libc digest {sha256(out / 'libc-a.raw.elf')} != {LIBC_RAW_SHA}")
    for copy in ("a", "b"):
        run([tool, "self", "--sign", "--in", out / f"libc-{copy}.raw.elf", "--out", out / f"libc-{copy}.prx"])
    if (out / "libc-a.prx").read_bytes() != (out / "libc-b.prx").read_bytes():
        raise Failed("ps5-native-tool self --sign is not deterministic")
    got = sha256(out / "libc-a.prx")
    if got != LIBC_SIGNED_SHA:
        raise Failed(f"rebuilt signed libc.prx digest {got} != {LIBC_SIGNED_SHA}")
    data = (out / "libc-a.prx").read_bytes()
    if b"BlackBearReloaded" not in data:
        raise Failed("rebuilt libc.prx lacks its attribution marker")
    for forbidden in (b"W:/Build", b"J013", b"Prospero_Release", b"sys/internal"):
        if forbidden in data:
            raise Failed(f"rebuilt libc.prx contains forbidden text {forbidden!r}")
    shutil.copy2(out / "libc-a.prx", libc)
    return tool, libc


# ---- the bundle

def assemble(work: Path, llvm: Path, zig: Path, sdk: Path, vulkan: Path, pit_bundle: Path, tool: Path, libc: Path,
             radv_src: Path, radv: tuple[Path, dict]) -> Path:
    bundle = work / "bundle"
    if bundle.exists():
        shutil.rmtree(bundle)
    for d in ("lib", "sdk_lib", "ld", "bin", "sce_module", "sce_sys", "include"):
        (bundle / d).mkdir(parents=True)
    prov: dict[str, dict] = {}

    def record(rel: str, how: str, src: str) -> None:
        prov[rel] = {"sha256": sha256(bundle / rel), "how": how, "from": src}

    target_lib = sdk / "target/lib"
    clang = [str(llvm / "clang"), *PS5_CFLAGS, "-isysroot", str(sdk), "-isystem", str(sdk / "target/include/c++/v1"),
             "-isystem", str(sdk / "target/include")]
    run([*clang, "-std=c++20", "-O2", "-fno-exceptions", "-fno-rtti", "-c", vulkan / "tooling/native/app_crt.cpp",
         "-o", bundle / "lib/app_crt.o"])
    record("lib/app_crt.o", "built here", "PS5_Vulkan 7f492b4 tooling/native/app_crt.cpp")
    env = {**os.environ, "ZIG_LIB_DIR": str(zig.parent / "lib")}
    tmp = work / "build" / "agc"
    tmp.mkdir(parents=True, exist_ok=True)
    for lib, src in (("libSceAgc", "vendor/ps5/sdk/stubs/agc_canary_link_stub.c"),
                     ("libSceAgcDriver", "vendor/ps5/sdk/stubs/agc_driver_canary_link_stub.c")):
        o = tmp / f"{lib}.o"
        run([*clang, "-std=c11", "-O2", "-fPIC", "-c", vulkan / src, "-o", o])
        run([zig, "ld.lld", "--shared", "-soname", f"{lib}.prx", "-o", bundle / f"lib/{lib}.so", o], env=env)
        record(f"lib/{lib}.so", "built here", f"PS5_Vulkan 7f492b4 {src}")
    shutil.copy2(target_lib / "libps5platform.a", bundle / "lib/libps5platform.a")
    record("lib/libps5platform.a", "built here", "PS5_PayloadSDK 611893f platform/")
    # The same tree as Pit Stop's copy: the same defined symbols (bytes differ with the compiler version).
    nm = [str(llvm / "llvm-nm"), "--defined-only", "-g", "--format=just-symbols"]
    def defined(a: Path) -> set:   # the layer's own and wrapper names (compiler-made helpers may differ by version)
        r = subprocess.run([*nm, str(a)], capture_output=True, text=True)
        if r.returncode:
            raise Failed(f"llvm-nm {a}: {r.stderr.strip()[-300:]}")
        return {w for w in r.stdout.split() if w.startswith(("ps5_", "__wrap_"))}
    ours, theirs = defined(bundle / "lib/libps5platform.a"), defined(pit_bundle / "lib/libps5platform.a")
    if not ours or not theirs:
        raise Failed("libps5platform.a: no ps5_* or __wrap_* symbols found to compare")
    if ours != theirs:
        raise Failed(f"libps5platform.a: defined symbols differ from Pit Stop's ({sorted(ours ^ theirs)[:10]})")

    # Upstream SDK v0.42 binaries; Pit Stop's bundle must carry the same bytes.
    for name in ("libc++.a", "libc++abi.a", "libunwind.a"):
        shutil.copy2(target_lib / name, bundle / "lib" / name)
        if sha256(bundle / "lib" / name) != sha256(pit_bundle / "lib" / name):
            raise Failed(f"{name}: SDK v0.42 and Pit Stop's bundle differ")
        record(f"lib/{name}", "prebuilt", "ps5-payload-sdk v0.42 release (= Pit Stop ps5-0.2.1 bundle)")
    for so in sorted(target_lib.glob("*.so")):
        shutil.copy2(so, bundle / "sdk_lib" / so.name)
        pit = pit_bundle / "sdk_lib" / so.name
        if pit.is_file() and sha256(pit) != sha256(so):
            raise Failed(f"{so.name}: SDK v0.42 and Pit Stop's bundle differ")
        record(f"sdk_lib/{so.name}", "prebuilt", "ps5-payload-sdk v0.42 release")
    for ar in ("libpthread.a", "libdl.a"):
        shutil.copy2(target_lib / ar, bundle / "sdk_lib" / ar)
        record(f"sdk_lib/{ar}", "prebuilt", "ps5-payload-sdk v0.42 release")
    shutil.copytree(sdk / "target/include", bundle / "sdk_include", symlinks=False, dirs_exist_ok=True)

    # RADV, built here (build_radv.py).
    archive, info = radv
    shutil.copy2(archive, bundle / "lib/libvulkan_radeon.ps5.a")
    (bundle / "lib/RADV-PROVENANCE.txt").write_text(
        "RADV for the PlayStation 5, built by tools/ps5/build_radv.py\n"
        + "".join(f"{k}: {v if isinstance(v, str) else json.dumps(v)}\n" for k, v in sorted(info.items()) if k != "key"))
    record("lib/libvulkan_radeon.ps5.a", "built here",
           f"PS5_Mesa {build_radv.REVISION[:7]} (src-radv) + tools/ps5/radv/*.patch ({', '.join(info['patches'])})")
    shutil.copy2(pit_bundle / "lib/libclang_rt.builtins-x86_64.a", bundle / "lib/libclang_rt.builtins-x86_64.a")
    record("lib/libclang_rt.builtins-x86_64.a", "prebuilt", "Pit Stop ps5-0.2.1 Linux builder (LLVM compiler-rt)")

    for ldf in ("tooling/psbc/ps5-pie-unwind.ld", "tooling/native/ps5-pie.ld", "tooling/native/app-symbols.map"):
        shutil.copy2(vulkan / ldf, bundle / "ld" / Path(ldf).name)
        record(f"ld/{Path(ldf).name}", "copied", f"PS5_Vulkan 7f492b4 {ldf}")
    shutil.copy2(tool, bundle / "bin/ps5-native-tool")
    record("bin/ps5-native-tool", "built here", "PS5_Vulkan 7f492b4 tooling/native + zlib 1.3.2")
    shutil.copy2(libc, bundle / "sce_module/libc.prx")
    (bundle / "sce_module/libc.prx.sha256").write_text(f"{LIBC_SIGNED_SHA} *libc.prx\n")
    record("sce_module/libc.prx", "built here (byte-identical to the recorded digest)",
           "PS5_Vulkan 7f492b4 tooling/native/libc_builder.cpp")
    # Pit Stop's title metadata as the template our param.json files are written from (ps5_link.param_json).
    shutil.copy2(pit_bundle / "sce_sys/param.json", bundle / "sce_sys/param.template.json")
    record("sce_sys/param.template.json", "copied", "Pit Stop ps5-0.2.1 Linux builder sce_sys/param.json")
    # The Vulkan headers RADV was built with (Mesa's include/), for the titles.
    shutil.copytree(radv_src / "include/vulkan", bundle / "include/vulkan")
    shutil.copytree(radv_src / "include/vk_video", bundle / "include/vk_video")
    # Licence texts of the parts linked into a title.
    shutil.copytree(pit_bundle / "licenses", bundle / "licenses")
    shutil.copy2(pit_bundle / "LEGAL.txt", bundle / "LEGAL.txt")
    (bundle / "PROVENANCE.json").write_text(json.dumps(prov, indent=2, sort_keys=True) + "\n")
    (bundle / "toolchain.json").write_text(json.dumps({
        "zig": str(zig), "llvm_bin": str(llvm), "sdk": str(sdk),
    }, indent=2) + "\n")
    return bundle


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--work", type=Path, default=Path(os.environ.get("RECOMPIA_PS5_TOOLCHAIN", DEFAULT_WORK)))
    ap.add_argument("--llvm-bin")
    ap.add_argument("--offline", action="store_true", help="use only downloads already in <work>/dl")
    a = ap.parse_args()
    work = a.work.resolve()
    try:
        check_host_commands()
        llvm = find_llvm(a.llvm_bin)
        zig = zig_for_host(work, a.offline)
        sdk_zip = unpack(work, "payload-sdk-v0.42", fetch(work, "payload-sdk-v0.42", a.offline))
        fork = only_child(unpack(work, "src-platform", fetch(work, "src-platform", a.offline)))
        vulkan = only_child(unpack(work, "src-ps5-vulkan", fetch(work, "src-ps5-vulkan", a.offline)))
        radv_src = only_child(unpack(work, "src-radv", fetch(work, "src-radv", a.offline)))
        zlib = only_child(unpack(work, "zlib-1.3.2", fetch(work, "zlib-1.3.2", a.offline)))
        builder = only_child(unpack(work, "pitstop-builder-linux", fetch(work, "pitstop-builder-linux", a.offline)))
        pit_bundle = builder / "setup/ps5-bundle"
        log(f"LLVM {llvm}, zig {zig}")
        sdk = build_sdk(work, llvm, sdk_zip, fork)
        log(f"SDK with the platform layer: {sdk}")
        tool, libc = build_host_tools(work, zlib, vulkan)
        log(f"ps5-native-tool built; libc.prx reproduced ({LIBC_SIGNED_SHA[:16]}...)")
        radv = build_radv.build(
            work, llvm, sdk, radv_src, sha256(fetch(work, "src-radv", True)), a.offline, run=run, sha256=sha256, log=log, failed=Failed,
            fetch_url=lambda url, want, dest: fetch_url(url, want, dest, a.offline))
        log(f"RADV built from source ({radv[1]['archive sha256'][:16]}...)")
        bundle = assemble(work, llvm, zig, sdk, vulkan, pit_bundle, tool, libc, radv_src, radv)
        log(f"bundle ready: {bundle}")
    except Failed as e:
        log(f"FAILED: {e}")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
