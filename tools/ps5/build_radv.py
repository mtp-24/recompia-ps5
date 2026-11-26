"""RADV for the PS5 (lib/libvulkan_radeon.ps5.a) built from source, for setup_toolchain.py.

The source is PS5_Mesa at REVISION (the src-radv archive Pit Stop publishes with its release), with the patches in
tools/ps5/radv/ applied in name order: Pit Stop's five ps5_mesa-*.patch (exploitizm/mkw-pit-stop 5e797ad tools/ps5, MIT; their
digest is the "patch sha256" in the PROVENANCE.txt of the RADV archive Pit Stop ships), then this project's own. It is built the
way PS5_Vulkan's tools/build-radv.sh builds its release variant (7f492b4; GPL-3.0-or-later, re-implemented here):

  1. mesa_clc and vtn_bindgen2, the build machine's tools that turn poly's OpenCL C kernels into SPIR-V and NIR, from the same
     source, in a Linux container (tools/ps5/radv/clc-host.Dockerfile: LLVM, Clang, libclc and the SPIR-V LLVM translator of
     one version, which macOS has not). The cross build runs them through small wrapper scripts that start the container.
  2. RADV for the console with meson and ninja on this machine, with the payload SDK's compiler wrappers over the LLVM the rest
     of the toolchain uses (tools/ps5/radv/ps5-cross.ini). Mesa's build Python modules come from tools/ps5/radv/requirements.txt
     (hash-pinned) in a venv; zlib is Mesa's own wrap (subprojects/zlib.wrap), its two files fetched by their pinned digests.

Everything goes under <work>/build/radv/. A build is reused while its inputs (source, patches, options, SDK revision, the LLVM,
meson and ninja versions, the container recipe) are unchanged; the provenance adds what the build ran with (the container's
image and tool versions, the Python, the patched files' digest).
"""

from __future__ import annotations

import hashlib
import json
import os
import shlex
import shutil
import subprocess
from pathlib import Path

HERE = Path(__file__).resolve().parent
RADV_DIR = HERE / "radv"
REVISION = "0f86253f674c425052948eb3cb116c81e646a734"   # PS5_Mesa, the commit of the src-radv archive (Pit Stop build_smoke.py MESA)
# tools/build-radv.sh release (PS5_Vulkan 7f492b4): Mesa's assertions and NIR validation off, the shader cache on with zlib from
# Mesa's own subproject (the SDK has none a cross build finds).
OPTIONS = ["-Dvulkan-drivers=amd", "-Dgallium-drivers=", "-Dplatforms=", "-Dradv-winsys=ps5",
           "-Dllvm=disabled", "-Damd-use-llvm=false", "-Dvideo-codecs=",
           "-Dbuildtype=debugoptimized", "-Db_ndebug=true",
           "-Dglx=disabled", "-Degl=disabled", "-Dgbm=disabled", "-Dopengl=false", "-Dgles1=disabled", "-Dgles2=disabled",
           "-Dvalgrind=disabled", "-Dlibunwind=disabled", "-Dzstd=disabled", "-Dzlib=enabled", "--force-fallback-for=zlib",
           "-Dexpat=disabled", "-Dxmlconfig=disabled", "-Dshader-cache=enabled", "-Dbuild-tests=false", "-Dvulkan-layers=",
           "-Dtools=", "-Dmesa-clc=system", f"-Dradv-build-id={REVISION}"]
CLC_OPTIONS = ["-Dbuildtype=release", "-Dmesa-clc=enabled", "-Dinstall-mesa-clc=true",
               "-Dgallium-drivers=", "-Dvulkan-drivers=", "-Dplatforms=", "-Dglx=disabled", "-Degl=disabled", "-Dgbm=disabled",
               "-Dopengl=false", "-Dgles1=disabled", "-Dgles2=disabled", "-Dllvm=enabled", "-Dshared-llvm=enabled",
               "-Dbuild-tests=false", "-Dvalgrind=disabled", "-Dlibunwind=disabled", "-Dzstd=disabled", "-Dxmlconfig=disabled",
               "-Dtools="]
CLC_TOOLS = {"mesa_clc": "src/compiler/clc/mesa_clc", "vtn_bindgen2": "src/compiler/spirv/vtn_bindgen2"}
# subprojects/zlib.wrap at REVISION: the files meson would download, by the digests the wrap pins (name in packagecache: url, sha256)
ZLIB_WRAP = {
    "zlib-1.3.1.tar.gz": ("https://zlib.net/fossils/zlib-1.3.1.tar.gz",
                          "9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23"),
    "zlib_1.3.1-1_patch.zip": ("https://wrapdb.mesonbuild.com/v2/zlib_1.3.1-1/get_patch",
                               "e79b98eb24a75392009cec6f99ca5cdca9881ff20bfa174e8b8926d5c7a47095"),
}
# Mesa's meson.build (python_exec_list) tries these names on PATH, newest first, and takes the first that has mako and packaging:
# each one is pointed at the venv's interpreter, so a host Python that happens to have them is never used instead.
PYTHON_NAMES = ["python3.16", "python3.15", "python3.14", "python3.13", "python3.12", "python3.11", "python3.10", "python3", "python"]


# The work folder's path, wherever it is, is written as this one into everything the compiler records (__FILE__ in RADV's messages, the
# source locations in lambdas' names from the SDK's libc++ headers, debug information), and the compiler's own headers (its resource
# folder, which an install's version is part of) as the other, so two work folders and two LLVM installs of one version build the same
# archive.
PATH_MAP = "/recompia-ps5-toolchain"
LLVM_MAP = "/llvm-resource"


def path_map_args(work: Path, llvm: Path, failed: type[Exception]) -> list[str]:
    resource = _version([llvm / "clang", "-print-resource-dir"], failed)
    for p in (str(work), resource):
        if any(c.isspace() for c in p) or "=" in p:
            raise failed(f"{p}: the RADV build needs a path without spaces or '=' (meson splits its compiler arguments on spaces)")
    flags = f"-ffile-prefix-map={work}={PATH_MAP} -ffile-prefix-map={resource}={LLVM_MAP}"
    return [f"-Dc_args={flags}", f"-Dcpp_args={flags}"]


def patches() -> list[Path]:
    return sorted(RADV_DIR.glob("*.patch"))


def patch_digest(files: list[Path]) -> str:
    """Pit Stop's build_radv.py digest of a patch set: each file's name, a NUL, its bytes, in name order."""
    h = hashlib.sha256()
    for p in files:
        h.update(p.name.encode("utf-8") + b"\0" + p.read_bytes())
    return h.hexdigest()


def touched_files(plist: list[Path]) -> list[str]:
    """The files the patches change (their "+++ b/..." lines), each once, in order."""
    out: list[str] = []
    for p in plist:
        for line in p.read_text(errors="replace").splitlines():
            if line.startswith("+++ b/"):
                f = line[6:].split("\t", 1)[0].strip()
                if f not in out:
                    out.append(f)
    return out


def _sha256_bytes(b: bytes) -> str:
    return hashlib.sha256(b).hexdigest()


def _version(cmd: list, failed: type[Exception]) -> str:
    """The first line a tool prints; a missing or failing tool is a `failed`, not a traceback."""
    try:
        r = subprocess.run([str(c) for c in cmd], capture_output=True, text=True)
    except OSError as e:
        raise failed(f"{cmd[0]} is needed to build RADV and does not run: {e}") from None
    if r.returncode:
        raise failed(f"{cmd[0]} is needed to build RADV and does not run: {(r.stdout + r.stderr).strip()[-200:]}")
    return ((r.stdout + r.stderr).strip().splitlines() or [""])[0]


def build(work: Path, llvm: Path, sdk: Path, radv_src: Path, source_sha: str, offline: bool, *, run, sha256, fetch_url, log,
          failed: type[Exception]) -> tuple[Path, dict]:
    """Builds RADV; returns the archive and its provenance (revision, patch digest, toolchain versions, archive digest)."""
    root = work / "build" / "radv"
    root.mkdir(parents=True, exist_ok=True)
    plist = patches()
    pdigest = patch_digest(plist)
    dockerfile = RADV_DIR / "clc-host.Dockerfile"
    image = "recompia-ps5-radv-clc:" + _sha256_bytes(dockerfile.read_bytes())[:12]
    _version(["patch", "--version"], failed)
    inputs = {"revision": REVISION, "source sha256": source_sha, "patch sha256": pdigest,
              "patches": [p.name for p in plist], "options": OPTIONS, "clc options": CLC_OPTIONS,
              "assertions": "off", "sdk": (sdk / ".ps5-sdk-revision").read_text().strip(),
              "llvm": _version([llvm / "llvm-config", "--version"], failed),
              "meson": _version(["meson", "--version"], failed), "ninja": _version(["ninja", "--version"], failed),
              "clc image": image,
              "cross file sha256": sha256(RADV_DIR / "ps5-cross.ini"),
              "requirements sha256": sha256(RADV_DIR / "requirements.txt"),
              "path map": [PATH_MAP, LLVM_MAP]}
    key = _sha256_bytes(json.dumps(inputs, sort_keys=True).encode())
    archive = root / "out" / "libvulkan_radeon.ps5.a"
    stamp = root / "out" / "inputs.json"
    if archive.is_file() and stamp.is_file():
        done = json.loads(stamp.read_text())
        if done.get("key") == key and done.get("archive sha256") == sha256(archive):
            return archive, done

    if shutil.which("docker") is None:
        raise failed("building RADV needs docker (the mesa_clc container): install it (docs/ps5/PLAYERS.md)")
    if subprocess.run(["docker", "info"], capture_output=True).returncode:
        raise failed("docker is installed but not running: colima start (macOS), start Docker Desktop (Windows, WSL2), "
                     "or start the docker service (Linux)")

    # 1. The patched source, made again whenever the source or the patches change, with the build trees that came from it. A hunk
    # applies only where its whole context is (no fuzz); the patched files' digest goes into the provenance, so a patch that lands
    # elsewhere on another machine shows.
    src = root / "src"
    src_stamp = root / "src.stamp"
    src_key = f"{source_sha} {pdigest}"
    if not (src_stamp.is_file() and src_stamp.read_text().strip() == src_key and (src / "meson.build").is_file()):
        for d in (src, root / "clc-build", root / "build"):
            if d.exists():
                shutil.rmtree(d)
        src_stamp.unlink(missing_ok=True)
        shutil.copytree(radv_src, src, symlinks=True)
        for p in plist:
            log(f"RADV: applying {p.name}")
            run(["patch", "-d", src, "-p1", "-N", "--batch", "-F", "0", "-i", p])
        for f in touched_files(plist):
            (src / (f + ".orig")).unlink(missing_ok=True)   # patch's backup when a hunk applied at an offset
        cache = src / "subprojects" / "packagecache"
        cache.mkdir(parents=True, exist_ok=True)
        for name, (url, want) in ZLIB_WRAP.items():
            got = fetch_url(url, want, root / "dl" / name)
            shutil.copy2(got, cache / name)
        src_stamp.write_text(src_key + "\n")
    h = hashlib.sha256()
    for f in touched_files(plist):
        h.update(f.encode() + b"\0" + (src / f).read_bytes())
    inputs["patched files sha256"] = h.hexdigest()

    # 2. mesa_clc and vtn_bindgen2 in the container, built again when the image or their options change. The work folder is mounted
    # at its own path (so it must be inside what the Docker VM shares: the home folder by default), so the paths ninja hands the
    # tools mean the same inside; the container runs as this user, so what it writes is ours.
    if subprocess.run(["docker", "image", "inspect", image], capture_output=True).returncode:
        if offline:
            raise failed(f"the container {image} is not built, and --offline was given")
        empty = root / "docker-context"
        empty.mkdir(exist_ok=True)
        log(f"RADV: building the container {image} (Ubuntu 24.04 with LLVM 18, libclc and the SPIR-V translator)")
        run(["docker", "build", "-t", image, "-f", dockerfile, empty])
    ids = f"{os.getuid()}:{os.getgid()}"
    docker = ["docker", "run", "--rm", "-i", "--user", ids, "-e", "HOME=/tmp", "-v", f"{work}:{work}"]
    image_id = _version(["docker", "image", "inspect", "--format", "{{.Id}}", image], failed)
    # The recipe pins the base image; the packages are Ubuntu's when the image was built, so their versions are recorded.
    inputs["clc image id"] = image_id
    inputs["clc tools"] = _version([*docker, image, "sh", "-c",
                                    "echo $(dpkg-query -W -f '${Package}=${Version} ' llvm-18-dev clang-18 libclc-18 "
                                    "libllvmspirvlib-18-dev spirv-tools) meson=$(meson --version)"], failed)
    clc_build = root / "clc-build"
    clc_stamp = root / "clc-build.stamp"
    clc_key = json.dumps([image_id, CLC_OPTIONS, src_key])
    if not (clc_stamp.is_file() and clc_stamp.read_text() == clc_key and (clc_build / "build.ninja").is_file()):
        if clc_build.exists():
            shutil.rmtree(clc_build)
        log("RADV: configuring mesa_clc and vtn_bindgen2 (in the container)")
        run([*docker, "-w", root, image, "meson", "setup", "--wrap-mode=nodownload", clc_build, src, *CLC_OPTIONS])
        clc_stamp.write_text(clc_key)
    log("RADV: building mesa_clc and vtn_bindgen2 (in the container)")
    run([*docker, "-w", root, image, "ninja", "-C", clc_build, *CLC_TOOLS.values()])

    # 3. Mesa's build Python, then RADV for the console. tool-bin goes first on PATH: the container's tools and the venv's Python
    # under every name Mesa looks for.
    venv = root / "venv"
    py = venv / "bin" / "python3"
    req_stamp = venv / ".requirements-sha256"
    if not (py.is_file() and req_stamp.is_file() and req_stamp.read_text().strip() == inputs["requirements sha256"]):
        if offline:
            raise failed(f"{venv} is missing or out of date, and --offline was given")
        if venv.exists():
            shutil.rmtree(venv)
        host_py = next(filter(None, map(shutil.which, ("python3.14", "python3.13", "python3.12", "python3.11", "python3.10"))),
                       None)
        if not host_py:
            raise failed("building RADV needs Python 3.10 to 3.14 on PATH (python3.14, ..., python3.10) for its venv")
        run([host_py, "-m", "venv", venv])
        run([py, "-m", "pip", "install", "-q", "--disable-pip-version-check", "--require-hashes", "-r", RADV_DIR / "requirements.txt"])
        req_stamp.write_text(inputs["requirements sha256"] + "\n")
    inputs["python"] = _version([py, "--version"], failed)
    tool_bin = root / "tool-bin"
    if tool_bin.exists():
        shutil.rmtree(tool_bin)
    tool_bin.mkdir()
    for name, rel in CLC_TOOLS.items():
        w = tool_bin / name
        w.write_text("#!/bin/sh\n# The build machine's " + name + " runs in the Linux container it was built in (tools/ps5/build_radv.py).\n"
                     f'exec {shlex.join(docker)} -w "$PWD" {shlex.quote(image)} {shlex.quote(str(clc_build / rel))} "$@"\n')
        w.chmod(0o755)
    for name in PYTHON_NAMES:   # a script, not a link: a venv's Python started through a link elsewhere does not find its venv
        w = tool_bin / name
        w.write_text(f'#!/bin/sh\nexec {shlex.quote(str(py))} "$@"\n')
        w.chmod(0o755)
    env = {**os.environ, "PATH": f"{tool_bin}:{os.environ.get('PATH', '')}", "LLVM_CONFIG": str(llvm / "llvm-config")}
    constants = root / "cross-constants.ini"
    constants.write_text(f"[constants]\nsdk = '{sdk}'\n")
    build_dir = root / "build"
    opt_stamp = build_dir / ".recompia-inputs"
    build_key = _sha256_bytes(json.dumps(inputs, sort_keys=True).encode())
    if not (build_dir / "build.ninja").is_file() or not opt_stamp.is_file() or opt_stamp.read_text() != build_key:
        if build_dir.exists():
            shutil.rmtree(build_dir)
        log("RADV: configuring the console build")
        run(["meson", "setup", "--wrap-mode=nodownload", build_dir, src, "--cross-file", constants,
             "--cross-file", RADV_DIR / "ps5-cross.ini", *OPTIONS, *path_map_args(work, llvm, failed)], env=env, log_to=root / "setup.log")
        opt_stamp.write_text(build_key)
    log("RADV: building libvulkan_radeon.a for the console (several minutes)")
    run(["ninja", "-C", build_dir, "src/amd/vulkan/libvulkan_radeon.a"], env=env, log_to=root / "build.log")
    archive.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(build_dir / "src/amd/vulkan/libvulkan_radeon.a", archive)
    done = {**inputs, "key": key, "archive sha256": sha256(archive)}
    stamp.write_text(json.dumps(done, indent=2, sort_keys=True) + "\n")
    return archive, done
