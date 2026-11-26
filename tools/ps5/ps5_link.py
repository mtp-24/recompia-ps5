"""Link PS5 title objects into a signed eboot.bin and stage the title folder, with the toolchain bundle that
tools/ps5/setup_toolchain.py assembles.

Adapted from Pit Stop's player builder (exploitizm/mkw-pit-stop at 5e797ad, MIT, tools/ps5/prepare_ps5.py:
_iter_elf_symbols, read_ar_defined, read_elf_dynsyms, link_ps5_eboot and its WRAP_SYMS/DEFSYM tables); see
tools/ps5/licenses/. Changes: no game runtime object (the caller passes all objects), no game tables, the title's
param.json is written from arguments, and only the licence texts of the parts a title links are staged. The post-link
check is Pit Stop's: every import must be exported by one of the SDK stub libraries or the AGC stubs.
"""

from __future__ import annotations

import hashlib
import json
import os
import shutil
import struct
import subprocess
from pathlib import Path


class LinkError(Exception):
    pass


WRAP_SYMS = (
    "pthread_create", "pthread_join", "pthread_detach", "fclose", "fflush",
    "malloc", "calloc", "realloc", "free", "posix_memalign", "aligned_alloc", "memalign",
    "malloc_usable_size", "reallocf", "reallocarray", "getline", "getdelim",
)
DEFSYM_CORE = (
    "qsort_r", "mkstemps", "openlog", "popen", "pclose", "open_memstream", "__xuname", "__assert",
    "__memset_chk", "regcomp", "regexec", "regfree", "regerror", "localtime_r", "newlocale", "freelocale",
    "strtod_l", "strtof_l", "dladdr", "utimensat", "localeconv_l", "strtoll_l", "strtoull_l", "strtold_l",
    "snprintf_l", "sscanf_l", "asprintf_l", "strcoll_l", "strxfrm_l", "strftime_l", "wcscoll_l", "wcsxfrm_l",
    "btowc_l", "wctob_l", "iswctype_l", "mbrlen_l", "mbrtowc_l", "mbsrtowcs_l", "mbsnrtowcs_l", "wcrtomb_l",
    "wcsnrtombs_l", "mbtowc_l", "___mb_cur_max_l", "___runetype_l", "___tolower_l", "___toupper_l",
    "__runes_for_locale", "catopen", "catgets", "catclose", "backtrace", "backtrace_symbols_fd",
    "__cxa_thread_atexit_impl",
    "arc4random", "arc4random_buf", "arc4random_uniform", "gmtime_r", "statvfs", "fstatvfs",
    "futimens", "clock_nanosleep", "getaddrinfo", "freeaddrinfo", "if_nameindex", "if_freenameindex",
    "opendir", "fdopendir", "readdir", "rewinddir", "dirfd", "closedir", "nl_langinfo", "nl_langinfo_l",
    "getpwuid_r", "posix_fallocate", "access",
    "openat", "unlinkat", "fchmodat", "fstatat", "mkdirat", "renameat", "memfd_create",
)
# Names the platform layer serves when its version has them (ps5_<name> in libps5platform.a). if_nametoindex and if_indextoname: the
# runtime's network services ask them (Pit Stop's list has neither; its game does not).
DEFSYM_OPT = ("localeconv", "strcasestr", "mkstemp", "readlink", "link", "symlink", "if_nametoindex", "if_indextoname")
IGNORED_NULL_LIBS = {"libkernel_sys.so", "libScePosixForWebKit.so"}


def sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def _iter_elf_symbols(data: bytes, section_type: int):
    """Yield (sym_type, sym_bind, shndx, value, name) from SHT_SYMTAB (2) or SHT_DYNSYM (11)."""
    if len(data) < 64 or data[:4] != b"\x7fELF" or data[4] != 2 or data[5] != 1:
        return
    e_shoff = struct.unpack_from("<Q", data, 40)[0]
    e_shentsize, e_shnum = struct.unpack_from("<HH", data, 58)
    if not e_shoff or e_shnum == 0:
        return
    sections = []
    for i in range(e_shnum):
        off = e_shoff + i * e_shentsize
        _, sh_type, sh_flags, _, sh_offset, sh_size, sh_link, _, _, sh_entsize = struct.unpack_from(
            "<IIQQQQIIQQ", data, off)
        sections.append((sh_type, sh_flags, sh_offset, sh_size, sh_link, sh_entsize))
    for sh_type, _, sh_offset, sh_size, sh_link, sh_entsize in sections:
        if sh_type != section_type or sh_link >= len(sections):
            continue
        strtab = data[sections[sh_link][2]: sections[sh_link][2] + sections[sh_link][3]]
        for off in range(sh_offset, sh_offset + sh_size, sh_entsize or 24):
            st_name, st_info, _, st_shndx, st_value, _ = struct.unpack_from("<IBBHQQ", data, off)
            if st_name >= len(strtab):
                continue
            end = strtab.find(b"\x00", st_name)
            name = strtab[st_name: end if end >= 0 else None].decode("utf-8", errors="ignore")
            yield st_info & 0xF, st_info >> 4, st_shndx, st_value, name


def read_ar_defined(path: Path) -> set:
    """Defined global/weak symbols in a Unix `ar` static library."""
    data = path.read_bytes()
    if not data.startswith(b"!<arch>\n"):
        raise LinkError(f"{path} is not an ar archive")
    out: set = set()
    off = 8
    longnames = b""
    while off + 60 <= len(data):
        hdr = data[off: off + 60]
        name = hdr[:16].decode("ascii", "replace").strip()
        size = int(hdr[48:58].decode("ascii").strip() or 0)
        body = data[off + 60: off + 60 + size]
        if name == "//":
            longnames = body
        elif name not in ("/", "/SYM64/", "__.SYMDEF", "__.SYMDEF SORTED"):
            for _, bind, shndx, _, sym in _iter_elf_symbols(body, 2):
                if sym and shndx != 0 and bind in (1, 2):
                    out.add(sym)
        off += 60 + size + (size & 1)
    del longnames
    return out


def read_elf_dynsyms(path: Path) -> tuple:
    """(defined, undefined) names in SHT_DYNSYM, without @version suffixes."""
    defined, undefined = set(), set()
    for _, _, shndx, _, name in _iter_elf_symbols(path.read_bytes(), 11):
        base = name.split("@", 1)[0]
        if base:
            (undefined if shndx == 0 else defined).add(base)
    return defined, undefined


def param_json(template: Path, title_id: str, content_suffix: str, title_name: str, flexible_mib: int, attribute3: int = 0,
               attribute: int = 0) -> dict:
    if len(title_id) != 9 or not title_id[:4].isalpha() or not title_id[4:].isdigit():
        raise LinkError(f"bad title id {title_id!r}")
    if len(content_suffix) != 16 or not content_suffix.isalnum() or not content_suffix.isupper():
        raise LinkError("the content id suffix must be 16 upper-case letters or digits")
    p = json.loads(template.read_text(encoding="utf-8"))
    p["titleId"] = title_id
    p["conceptId"] = title_id[4:]
    p["contentId"] = f"UP9000-{title_id}_00-{content_suffix}"
    p["contentVersion"] = "01.000.000"
    p.setdefault("localizedParameters", {}).setdefault("en-US", {})["titleName"] = title_name
    p.setdefault("kernel", {})["flexibleMemorySize"] = flexible_mib << 20
    p["attribute"] = attribute
    p["attribute3"] = attribute3
    p.pop("amm", None)
    return p


def link_title(bundle: Path, zig: Path, objects: list, work: Path, out_dir: Path, *, title_id: str,
               content_suffix: str, title_name: str, flexible_mib: int, icon: Path = None, ld_flags: tuple = (),
               roots: tuple = (), legal: Path = None, attribute3: int = 0, attribute: int = 0) -> dict:
    """Link objects into <out_dir>/eboot.bin and stage sce_sys/, sce_module/ and the licence notices.

    `objects` may hold archives and group markers (--start-group, --end-group) in link order; `ld_flags` go to the final link;
    `roots` are symbols the relocatable link keeps besides main and catchReturnFromMain (one --gc-sections root each);
    `legal` is the title's LEGAL.txt (default: licenses/LEGAL.title.txt, the test titles' notice: no game code)."""
    link_dir = work / "link"
    link_dir.mkdir(parents=True, exist_ok=True)
    ld = [str(zig), "ld.lld"]
    env = {**os.environ, "ZIG_LIB_DIR": str(zig.parent / "lib")}
    lib = bundle / "lib"
    app_crt = lib / "app_crt.o"
    agc_stubs = [lib / "libSceAgc.so", lib / "libSceAgcDriver.so"]
    radv = lib / "libvulkan_radeon.ps5.a"
    platform_a = lib / "libps5platform.a"
    cxx_libs = [lib / "libc++.a", lib / "libc++abi.a", lib / "libunwind.a",
                lib / "libclang_rt.builtins-x86_64.a", platform_a]
    sdk_lib = bundle / "sdk_lib"
    ld_dir = bundle / "ld"
    native_tool = bundle / "bin/ps5-native-tool"
    for req in (app_crt, radv, platform_a, ld_dir / "ps5-pie-unwind.ld", ld_dir / "app-symbols.map", native_tool,
                *agc_stubs, *cxx_libs):
        if not req.is_file():
            raise LinkError(f"missing PS5 link input: {req}")

    combined = link_dir / "combined.o"
    keep = [a for sym in ("main", "catchReturnFromMain", *roots) for a in ("-u", sym)]
    r = subprocess.run([*ld, "-r", "--gc-sections", *keep, *(str(o) for o in objects), "-o", str(combined)],
                       capture_output=True, text=True, env=env)
    if r.returncode:
        raise LinkError(f"relocatable link failed: {r.stderr.strip()[-600:]}")

    platform_syms = read_ar_defined(platform_a)
    defsyms = list(DEFSYM_CORE) + [o for o in DEFSYM_OPT if f"ps5_{o}" in platform_syms]
    local_map = link_dir / "radv-platform-local.map"
    local_map.write_text("{\n    local:\n" + "".join(f"        {n};\n" for n in defsyms) + "};\n", encoding="utf-8")
    flags = [
        "-m", "elf_x86_64", "-pie", "-z", "max-page-size=0x4000", "--hash-style=gnu",
        "-T", str(ld_dir / "ps5-pie-unwind.ld"), "-L", str(ld_dir), "--eh-frame-hdr",
        *(f"--wrap={n}" for n in WRAP_SYMS),
        *(f"--defsym={n}=ps5_{n}" for n in defsyms),
        "--version-script", str(local_map), "--version-script", str(ld_dir / "app-symbols.map"),
        "--exclude-libs=ALL", "-e", "_start", *ld_flags,
    ]
    sdk_sos = sorted(sdk_lib.glob("*.so"))
    inputs = [
        str(app_crt), str(combined), *(str(p) for p in agc_stubs),
        "-L", str(sdk_lib),
        "--whole-archive", str(radv), "--no-whole-archive",
        "--start-group", *(str(p) for p in cxx_libs), "--end-group",
        "--as-needed", *(str(p) for p in sdk_sos),
    ]
    pie_elf = link_dir / "pie.elf"
    rsp = link_dir / "final-link.rsp"
    rsp.write_text("\n".join(f'"{x}"' for x in [*flags, *inputs]) + "\n", encoding="utf-8")
    r = subprocess.run([*ld, f"@{rsp}", "-o", str(pie_elf)], capture_output=True, text=True, env=env)
    if r.returncode:
        raise LinkError(f"final ELF link failed: {r.stderr.strip()[-900:]}")

    elf_def, elf_undef = read_elf_dynsyms(pie_elf)
    if "ps5_localeconv" in platform_syms and "localeconv" in elf_undef:
        raise LinkError("localeconv is not bound to libps5platform's ps5_localeconv")
    exported: set = set()
    for so in [*sdk_sos, *agc_stubs]:
        if so.name not in IGNORED_NULL_LIBS:
            exported |= read_elf_dynsyms(so)[0]
    null_imports = sorted(elf_undef - exported - elf_def)
    if null_imports:
        raise LinkError(f"unresolved imports in the ELF: {' '.join(null_imports[:30])}")

    if out_dir.exists():
        shutil.rmtree(out_dir)
    out_dir.mkdir(parents=True)
    raw = link_dir / "eboot.elf"
    cmd = [str(native_tool), "link", "--in", str(pie_elf), "--out", str(raw), "--stub-dir", str(sdk_lib)]
    for stub in agc_stubs:
        cmd += ["--stub", str(stub)]
    cmd += ["--module-sdk", "0x02000009", "--companion-sdk", "0x08050001", "--file-name", "eboot.elf"]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode:
        raise LinkError(f"ps5-native-tool link failed: {(r.stdout + r.stderr).strip()[-600:]}")
    eboot = out_dir / "eboot.bin"
    r = subprocess.run([str(native_tool), "self", "--sign", "--in", str(raw), "--out", str(eboot),
                        "--magic", "0x1D3D154F"], capture_output=True, text=True)
    if r.returncode:
        raise LinkError(f"ps5-native-tool sign failed: {(r.stdout + r.stderr).strip()[-600:]}")
    r = subprocess.run([str(native_tool), "self", "--inspect", "--file", str(eboot)], capture_output=True, text=True)
    if r.returncode:
        raise LinkError(f"signed eboot.bin failed inspect: {(r.stdout + r.stderr).strip()[-600:]}")
    (link_dir / "inspect.txt").write_text(r.stdout + r.stderr, encoding="utf-8")

    sce_sys = out_dir / "sce_sys"
    sce_sys.mkdir()
    param = param_json(bundle / "sce_sys/param.template.json", title_id, content_suffix, title_name, flexible_mib, attribute3, attribute)
    (sce_sys / "param.json").write_text(json.dumps(param, indent=2) + "\n", encoding="utf-8")
    if icon and icon.is_file():
        shutil.copy2(icon, sce_sys / "icon0.png")
    libc = bundle / "sce_module/libc.prx"
    want = (bundle / "sce_module/libc.prx.sha256").read_text().split()[0]
    if sha256(libc) != want:
        raise LinkError("libc.prx does not match its recorded digest")
    (out_dir / "sce_module").mkdir()
    shutil.copy2(libc, out_dir / "sce_module/libc.prx")
    # Licence texts of the parts this title links (not Pit Stop's game runtime, opus, libvpx or zstd), and ours.
    ours = Path(__file__).resolve().parent / "licenses"
    shutil.copy2(legal or ours / "LEGAL.title.txt", out_dir / "LEGAL.txt")
    for part in ("platform", "ps5-vulkan", "radv", "llvm-runtime", "title"):
        shutil.copytree(bundle / "licenses" / part, out_dir / "licenses" / part)
    (out_dir / "licenses/tools-ps5").mkdir()
    for name in ("LICENSE.mkw-pit-stop", "LICENSE.totk-pc-recomp", "README.md"):
        shutil.copy2(ours / name, out_dir / "licenses/tools-ps5" / name)
    return {"imports": sorted(elf_undef - elf_def), "pie_elf": str(pie_elf)}
