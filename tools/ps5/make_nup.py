#!/usr/bin/env python3
"""Pack the player's verified ExeFS and RomFS into one stored .nup package for the PS5 title, and check it round-trips.

Why: a title sees only its own folder (docs/ps5/DESIGN.md section 1), and the runtime serves the ExeFS and the RomFS from a .nup package in
place (runtime/include/nxrt/nup.h): RomFS reads and module loads are positioned reads of the one file, nothing is unpacked. One file is
also one transfer and one checksum instead of a tree. Files are stored, not compressed: the reader refuses compressed
files, which have no random access.

  1. check  the ExeFS against game-build/release_b/dump_hashes.json (SHA-256 of every file it names), so only the supported build's
            modules are packed; after writing, the package's ExeFS must be exactly those files. The RomFS is checked by its file count
            and total size only: dump_hashes.json holds no RomFS hashes, so a RomFS of the right shape with other contents passes. Its
            contents are the dump's, and step 3 proves the package serves those bytes;
  2. write  NUP v1 (the format's SPEC.md, https://github.com/a55uka/nup, MIT): a 128-byte superblock, the table of contents (one update
            package, the dump's update version, whose exefs/ and romfs/ are the two folders), then every file's bytes, 16-byte aligned,
            each with its SHA-256 in the table. The table is sized first and written last, so every file is read once. Written to
            <out>.part and renamed only after both checks pass;
  3. check  the runtime's own reader (runtime/apps/nup_list.cpp, target nxrt_nup_list of a desktop build) lists the package; every
            file it would serve must be a source file, at an extent whose bytes hash to that file's SHA-256, and no source file may be
            missing.
The writer is adapted from Mario Kart World: Pit Stop's tools/ps5/nup_writer.py (exploitizm/mkw-pit-stop at 5e797ad, MIT; see
tools/ps5/licenses/): an ExeFS beside the RomFS, an update package instead of a base one, the dump checks and the reader check are ours.

The package is game data: write it to the work folder, never into the repository.

Usage: python3 -I tools/ps5/make_nup.py --exefs DIR --romfs DIR --out FILE.nup --lister PATH/nxrt_nup_list
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import struct
import subprocess
import sys
import uuid
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
DUMP_HASHES = ROOT / "game-build/release_b/dump_hashes.json"

HEADER = struct.Struct("<4sHHQQ32sQQII16s32s")   # 0x80
TOC_HEAD = struct.Struct("<4sIQQQQQ")            # 0x30
PKG = struct.Struct("<QIIIIBBHIQI20s")          # 0x40
DIR = struct.Struct("<IIIIQ")                    # 0x18
FILE = struct.Struct("<IIQQQ32sBBH12s")         # 0x50
KIND_UPDATE = 1
CHUNK = 1 << 20


def align(n: int, a: int = 16) -> int:
    return (n + a - 1) // a * a


def sha256_file(path: Path) -> bytes:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while chunk := f.read(CHUNK):
            h.update(chunk)
    return h.digest()


def check_dump(exefs: Path) -> dict:
    """Stops unless the ExeFS's modules (every name in the table) are the supported build's; returns dump_hashes.json. The RomFS's
    file count and total size are checked after writing, against what was written (check_written), so a file the writer skips (a
    symbolic link) cannot pass; the table has no RomFS hashes, so its contents are not checked here."""
    want = json.loads(DUMP_HASHES.read_text())
    for name, digest in want["sha256"].items():
        f = exefs / name
        if not f.is_file() or f.is_symlink():
            sys.exit(f"make_nup: {exefs} has no regular file {name}")
        if sha256_file(f).hex() != digest:
            sys.exit(f"make_nup: {f} is not the supported build's {name} ({DUMP_HASHES.name})")
    return want


# What macOS leaves in a folder it shows or copies (Finder's .DS_Store, the ._ files of an exFAT or network copy, a volume's indexes):
# never part of a dump, so the walk leaves them out of the package and the shape checks.
MAC_JUNK = {".DS_Store", ".Spotlight-V100", ".fseventsd", ".Trashes", ".TemporaryItems", ".DocumentRevisions-V100", ".localized",
            ".apdisk", ".VolumeIcon.icns"}


def mac_junk(name: str) -> bool:
    return name in MAC_JUNK or name.startswith("._")


def check_romfs_shape(romfs: Path, want: dict) -> None:
    """Stops unless the RomFS folder holds the table's file count and total size (macOS metadata left out), before anything is
    written: a stat-only walk, so a wrong or incomplete RomFS fails in seconds, not after the 7 GB copy. check_written checks the
    package again after writing."""
    count = total = 0
    for top, subs, regs in os.walk(romfs):   # what write_nup packs: regular files that are not links, macOS metadata left out
        subs[:] = [d for d in subs if not mac_junk(d) and not (Path(top) / d).is_symlink()]
        for n in regs:
            p = Path(top) / n
            if mac_junk(n) or p.is_symlink() or not p.is_file():
                continue
            count += 1
            total += p.stat().st_size
    if count != want["romfs"]["files"] or total != want["romfs"]["bytes"]:
        sys.exit(f"make_nup: {romfs} holds {count} files of {total} bytes; the supported build's RomFS has {want['romfs']['files']} "
                 f"of {want['romfs']['bytes']}: give the complete RomFS of update {want['version']} (the update over the base game)")


def check_written(written: dict, sizes: dict, want: dict) -> None:
    """What was written must be the table's ExeFS (those names, those SHA-256) and a RomFS of its file count and total size (a shape
    check: the table has no RomFS hashes)."""
    exefs = {path: sha.hex() for (tree, path), sha in written.items() if tree == "exefs"}
    if exefs != want["sha256"]:
        sys.exit("make_nup: the package's ExeFS is not exactly the supported build's modules")
    rom = [key for key in written if key[0] == "romfs"]
    total = sum(sizes[key] for key in rom)
    if len(rom) != want["romfs"]["files"] or total != want["romfs"]["bytes"]:
        sys.exit(f"make_nup: the package's RomFS holds {len(rom)} files of {total} bytes; the supported build's has "
                 f"{want['romfs']['files']} of {want['romfs']['bytes']}")


def write_nup(trees: dict, out: Path, title_id: int, version: int, exefs_names: set) -> tuple:
    """Packages trees {"exefs": folder, "romfs": folder} as one update package at `out` (only the ExeFS files named in exefs_names;
    the rest of that folder, such as a .DS_Store, stays out); returns ({(tree, path): sha256}, {(tree, path): size}). The superblock
    carries a random package id (the format's), so two runs over the same files differ in that field."""
    dirs: list[list] = []      # [name, first_child, child_count]
    files: list[list] = []     # [name, size, offset, sha256, path, tree, relpath]
    children: list[int] = []
    names = bytearray()
    name_at: dict[str, tuple[int, int]] = {}

    def name(s: str) -> tuple[int, int]:
        if s not in name_at:
            b = s.encode("utf-8")
            name_at[s] = (len(names), len(b))
            names.extend(b)
        return name_at[s]

    def new_dir(nm: str) -> int:
        dirs.append([nm, 0, 0])
        return len(dirs) - 1

    # The tree breadth first, each directory's children contiguous in the child list (folders, then files, by name).
    root = new_dir("")
    tops = {t: new_dir(t) for t in ("exefs", "romfs")}
    dirs[root][1:] = [0, len(tops)]
    children += list(tops.values())
    pending = [(tops[t], Path(trees[t]), t, "") for t in tops]
    file_nodes: list[tuple[int, int]] = []   # (slot in children, file index): fixed up once the folder count is known
    while pending:
        d, folder, tree, rel = pending.pop(0)
        entries = sorted(os.scandir(folder), key=lambda e: e.name)
        subs = [e for e in entries if e.is_dir(follow_symlinks=False) and not mac_junk(e.name)]
        regs = [e for e in entries if e.is_file(follow_symlinks=False) and not mac_junk(e.name)
                and (tree != "exefs" or rel or e.name in exefs_names)]
        dirs[d][1], dirs[d][2] = len(children), len(subs) + len(regs)
        for e in subs:
            i = new_dir(e.name)
            children.append(i)
            pending.append((i, Path(e.path), tree, rel + e.name + "/"))
        for e in regs:
            file_nodes.append((len(children), len(files)))
            children.append(-1)
            files.append([e.name, e.stat().st_size, 0, b"", Path(e.path), tree, rel + e.name])
    for slot, fi in file_nodes:
        children[slot] = len(dirs) + fi
    for d in dirs:
        if d[0]:
            name(d[0])
    for f in files:
        name(f[0])

    toc_size = TOC_HEAD.size + PKG.size + len(dirs) * DIR.size + len(files) * FILE.size + 4 * len(children)
    str_off = toc_size
    toc_size += len(names)
    blob = align(HEADER.size + toc_size)
    total, done, shown = sum(f[1] for f in files), 0, -1
    with out.open("wb") as fo:
        fo.truncate(blob)
        fo.seek(blob)
        pos = blob
        for f in files:   # the data, in the order of the table: each file read once, hashed as it is copied
            h = hashlib.sha256()
            f[2] = pos if f[1] else 0
            copied = 0
            with f[4].open("rb") as fi:
                while chunk := fi.read(CHUNK):
                    h.update(chunk)
                    fo.write(chunk)
                    copied += len(chunk)
            if copied != f[1]:
                sys.exit(f"make_nup: {f[4]} changed while it was copied ({copied} bytes, {f[1]} listed)")
            done += copied
            pad = align(pos + f[1]) - (pos + f[1])
            fo.write(b"\0" * pad)
            pos += f[1] + pad
            f[3] = h.digest()
            pct = done * 100 // max(total, 1)
            if pct // 10 != shown:
                shown = pct // 10
                print(f"make_nup: {pct}% written", file=sys.stderr)
        file_size = pos
        toc = bytearray(TOC_HEAD.pack(b"TOC\x01", 1, len(dirs), len(files), str_off, len(names), 0))
        toc += PKG.pack(title_id, root, tops["exefs"], tops["romfs"], version, KIND_UPDATE, 0, 0, 0, 0, 0, b"")
        for nm, first, count in dirs:
            off, ln = name(nm) if nm else (0, 0)
            toc += DIR.pack(off, ln, first, count, 0)
        for nm, size, offset, sha, *_ in files:
            off, ln = name(nm)
            toc += FILE.pack(off, ln, size, offset, size, sha, 0, 0, 0, b"")
        toc += struct.pack(f"<{len(children)}I", *children)
        toc += names
        assert len(toc) == toc_size
        fo.seek(0)
        fo.write(HEADER.pack(b"NUP\x01", HEADER.size, 1, HEADER.size, toc_size, hashlib.sha256(toc).digest(), blob,
                             file_size, 1, 0, uuid.uuid4().bytes, b""))
        fo.write(toc)
        fo.flush()
        os.fsync(fo.fileno())
    return {(f[5], f[6]): f[3] for f in files}, {(f[5], f[6]): f[1] for f in files}


def check_with_reader(lister: Path, package: Path, written: dict, version: int) -> None:
    """The runtime's reader must serve exactly the written files, each at an extent holding its bytes."""
    r = subprocess.run([str(lister), str(package)], capture_output=True, text=True)
    if r.returncode:
        sys.exit(f"make_nup: the runtime's reader refuses {package}: {r.stderr.strip()}")
    lines = r.stdout.splitlines()
    if not lines or lines[0] != f"version {version}":
        sys.exit(f"make_nup: the runtime's reader reports {lines[:1]}, not version {version}")
    seen: set = set()
    with package.open("rb") as f:
        for line in lines[1:]:
            tree, path, offset, size = line.split("\t")
            key = (tree, path)
            if key not in written:
                sys.exit(f"make_nup: the reader serves {tree}/{path}, which was not written")
            if key in seen:
                sys.exit(f"make_nup: the reader serves {tree}/{path} twice")
            seen.add(key)
            h = hashlib.sha256()
            f.seek(int(offset))
            left = int(size)
            while left:
                chunk = f.read(min(CHUNK, left))
                if not chunk:
                    sys.exit(f"make_nup: {tree}/{path} runs past the end of the package")
                h.update(chunk)
                left -= len(chunk)
            if h.digest() != written[key]:
                sys.exit(f"make_nup: {tree}/{path} reads back with another SHA-256 than its source")
    missing = sorted(set(written) - seen)
    if missing:
        sys.exit(f"make_nup: the reader does not serve {len(missing)} written files, such as {missing[0]}")
    print(f"make_nup: the runtime's reader serves all {len(seen)} files, each byte for byte its source", file=sys.stderr)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--exefs", type=Path, required=True, help="the dump's ExeFS (checked against dump_hashes.json)")
    ap.add_argument("--romfs", type=Path, required=True, help="the update's complete RomFS")
    ap.add_argument("--out", type=Path, help="the package to write (in the work folder)")
    ap.add_argument("--lister", type=Path, help="nxrt_nup_list from a desktop build of runtime/")
    ap.add_argument("--check-only", action="store_true", help="check the dump (ExeFS hashes, RomFS shape) and write nothing")
    a = ap.parse_args()
    if a.check_only:
        check_romfs_shape(a.romfs, check_dump(a.exefs))
        print(f"make_nup: {a.exefs} and {a.romfs} are the supported build's ExeFS and a RomFS of its shape")
        return 0
    if a.out is None or a.lister is None:
        ap.error("--out and --lister are needed unless --check-only is given")
    out = a.out.absolute()
    if ROOT in out.resolve().parents:
        sys.exit("make_nup: the package is game data: write it outside the repository")
    want = check_dump(a.exefs)
    check_romfs_shape(a.romfs, want)
    m = re.search(r"update (\d+)", want["version"])
    if not m:
        sys.exit(f"make_nup: {DUMP_HASHES.name} names no update version")
    version = int(m.group(1))
    out.parent.mkdir(parents=True, exist_ok=True)
    # Written and checked as <out>.part, renamed only once every check has passed: a package that fails never takes the name.
    part = out.with_name(out.name + ".part")
    written, sizes = write_nup({"exefs": a.exefs, "romfs": a.romfs}, part, int(want["program_id"], 16), version, set(want["sha256"]))
    check_written(written, sizes, want)
    check_with_reader(a.lister, part, written, version)
    os.replace(part, out)
    digest = hashlib.sha256()
    with out.open("rb") as f:
        while chunk := f.read(8 * CHUNK):
            digest.update(chunk)
    print(f"make_nup: {out}: {out.stat().st_size} bytes, {len(written)} files, SHA-256 {digest.hexdigest()}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
