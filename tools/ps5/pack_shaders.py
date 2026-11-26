#!/usr/bin/env python3
"""Copy the whole translated shader cache into a shader archive for the PS5 title, and check it round-trips.

Why: the desktop launcher keeps its translated cache as loose <hash>.spv files, as a shader archive, or partly both. The archive is
segment files <cache>.archive/NNNNNN.pack beside the cache directory, each a 32-byte header, one zstd frame per shader and an index of
40-byte entries (runtime/src/gfx/nvn/nvn_shaders.cpp "the shader archive", the one reader of the desktop and the PS5 builds; the
launcher writes it in launcher/src-tauri/src/shader_archive.rs). The PS5 reads the same layout with no loose shader at all. This tool
reads the launcher's cache in any of its states and writes a clean archive of exactly the translated shaders, so the cache it reads
from stays as it is and the PS5 gets a few dozen files of about a quarter of the size:
  <out>/shader_cache/spirv/results.tsv       the translation table (what makes a shader count as translated), copied as it is
  <out>/shader_cache/spirv.archive/*.pack    every translated shader, by hash
Segments close at 512 MiB of SPIR-V or 4000 shaders and use zstd level 6, the launcher's values. Each is written as .pack.tmp, read back
and compared, then renamed. Everything is written under <out>/shader_cache.part/ and renamed to <out>/shader_cache/ only after the check
below passes, so a stopped or failed run never leaves a shader_cache/ that looks complete.

What is packed: exactly the shaders the copied results.tsv lists as translated. A shader translated again has a second row and the last
row is its current one, as the runtime's shader cache keeps it (ShaderCache::open in nvn_shaders.cpp). Translated is "ok", "ok-retry"
(made by the translator's second attempt) or "invalid" (made, then failed spirv-val; the launcher runs the translator without
spirv-val, so its caches have none), or every row when the table has no status column: those are the rows the translator
(tools/shaders/harness/Program.cs) wrote SPIR-V for, which the runtime serves without reading the status. A translated shader the
runtime then refuses (its SPIR-V does not reflect against its row) stops the check by name rather than going missing on the PS5.
Each is taken where the runtime takes it: its loose <hash>.spv when there is one (whole 32-bit
words, 1 byte to 64 MiB, or the run stops by name), else its copy in the highest-numbered segment of <cache>.archive/. A shader in
neither, a segment whose header or index does not read, or a frame that does not decompress to its size stops the run by name. A row
with another status (a failed translation) has no shader and is counted only. A loose .spv or archived shader with no translated row
(an orphan) is left out and counted, and every copy the runtime would not serve (an archived copy of a shader with a loose file, an
older segment's copy) is left out too: the runtime never asks for them.

The check: nxrt_shader_archive_check (runtime/apps/shader_archive_check.cpp, a developer tool of a desktop build) opens the written
cache through the runtime's own ShaderCache and must serve every packed shader (the list this tool gives it) from the archive byte
for byte against a reference folder of <hash>.spv files; it applies the same rule to the same list, so the two cannot disagree on what
passes. The shaders taken from loose files are checked against the source folder itself. The ones taken from the source archive are
read from it again and written to <out>/shader_cache.part/check/spirv/ (at most 2 GiB at a time, deleted after each run), so the
check never needs room for the whole cache unpacked. A failed or interrupted run removes that folder too; one a hard kill leaves is
removed by the next run, with the rest of shader_cache.part/.

--check-only finds every translated shader in the source the same way (the table and the archive's indexes are read, not the
shaders) and stops, in seconds: make_title.py runs it before its long steps, so a cache copied without its spirv.archive/ fails there.

The archive is game data: write it to the work folder, never into the repository. Needs Python 3.14 or later (compression.zstd). Run
it with the launcher closed: the launcher moves loose shaders into its archive while it packs.

Usage: python3.14 -I tools/ps5/pack_shaders.py --spirv CACHE_DIR --out DIR --checker PATH/nxrt_shader_archive_check [--threads N]
       python3.14 -I tools/ps5/pack_shaders.py --spirv CACHE_DIR --check-only
"""

from __future__ import annotations

import argparse
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from typing import NamedTuple

if sys.version_info < (3, 14):
    sys.exit("pack_shaders: needs Python 3.14 or later (compression.zstd)")
from compression import zstd  # noqa: E402

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
MAGIC = b"NXSPACK1"
VERSION = 1
HEADER = struct.Struct("<8sIIQQ")      # magic, version, count, index offset, reserved: 32 bytes
ENTRY = struct.Struct("<16sQQII")      # hash, line hash (0: unused by the archive), offset, csize, usize: 40 bytes
LEVEL = 6
SEGMENT_RAW = 512 << 20
SEGMENT_MAX = 4000
MAX_SHADER = 64 << 20
CHECK_RAW = 2 << 30                    # archived shaders written out for one checker run
# the statuses packed: the rows the runtime can serve with SPIR-V the translator (tools/shaders/harness/Program.cs) wrote
SPIRV_STATUS = frozenset({"ok", "ok-retry", "invalid"})


class Damaged(Exception):
    """The source cache cannot give a shader: the message names it and what to do."""


class Archived(NamedTuple):
    """Where a shader's newest copy is in the source archive."""
    seg: Path
    offset: int
    csize: int
    usize: int


def translated(results: Path) -> tuple:
    """(hashes whose last row has a status in SPIRV_STATUS, hashes whose last row says otherwise) of a results.tsv, rows kept as the
    runtime's shader cache keeps them: the first line names the columns, the hash is the first column, a later row of a hash replaces
    the earlier one. A row too short to have a status counts as not translated."""
    lines = results.read_bytes().decode("utf-8", "replace").split("\n")
    header = lines[0].rstrip("\r").split("\t")
    if "resources" not in header:
        sys.exit(f"pack_shaders: {results} has no resources column (the runtime would not open it)")
    status = header.index("status") if "status" in header else -1
    last = {}
    for line in lines[1:]:
        cols = line.rstrip("\r").split("\t")
        if cols[0]:
            last[cols[0]] = cols[status] if 0 <= status < len(cols) else ("ok" if status < 0 else "")
    ok = sorted(h for h, st in last.items() if st in SPIRV_STATUS)
    return ok, sorted(h for h, st in last.items() if st not in SPIRV_STATUS)


def segments(adir: Path) -> list:
    """The segment files of the archive folder adir in number order: NNNNNN.pack, as the runtime names them (a .pack.tmp the
    launcher is still writing does not match)."""
    if not adir.is_dir():
        return []
    return [adir / n for n in sorted(os.listdir(adir))
            if len(n) == 11 and n.endswith(".pack") and all(c in "0123456789" for c in n[:6])]


def archive_index(adir: Path) -> tuple:
    """({hash: Archived} of the newest copy of every shader in the archive folder adir, entries skipped), read as the runtime reads it
    (ShaderCache::archive_open): NNNNNN.pack in number order, a later segment wins, an entry out of bounds or with a size the runtime
    refuses is skipped. A segment whose header or index does not read raises Damaged: the runtime would skip it, and its shaders
    with it."""
    out, skipped = {}, 0
    for p in segments(adir):
        size = p.stat().st_size
        with p.open("rb") as f:
            head = f.read(HEADER.size)
            ok = len(head) == HEADER.size
            if ok:
                magic, version, count, index_at, _ = HEADER.unpack(head)
                ok = (magic == MAGIC and version == VERSION and count <= 1_000_000 and index_at >= HEADER.size
                      and index_at + count * ENTRY.size == size)
            if ok:
                f.seek(index_at)
                idx = f.read(count * ENTRY.size)
                ok = len(idx) == count * ENTRY.size
        if not ok:
            raise Damaged(f"the shader archive's segment {p} is damaged (its header or index does not read): copy the shader cache "
                          f"again; if Recompia's own copy is damaged too, set its shaders up again there")
        for i in range(count):
            h, _, off, csize, usize = ENTRY.unpack_from(idx, i * ENTRY.size)
            if off < HEADER.size or csize == 0 or off + csize > index_at or usize == 0 or usize % 4 or usize > MAX_SHADER:
                skipped += 1
                continue
            out[h.decode("latin-1")] = Archived(p, off, csize, usize)
    return out, skipped


def locate(spirv: Path, want: list) -> list:
    """(hash, source) of every shader in `want`, by hash: its loose file (a Path) when there is one, else its archived copy (Archived),
    as the runtime picks. Stops, naming them, if one is in neither, or its loose file is one the runtime refuses."""
    files = {}
    for e in os.scandir(spirv):
        name = e.name
        if len(name) == 20 and name.endswith(".spv") and all(c in "0123456789abcdefABCDEF" for c in name[:16]):
            files[name[:16]] = Path(e.path)
    # The indexes are read after the listing: a shader the launcher moves into a new segment in between is found in that segment.
    adir = spirv.with_name(spirv.name + ".archive")
    archived, skipped = archive_index(adir)
    missing = [h for h in want if h not in files and h not in archived]
    bad = [h for h in want if h in files and (lambda n: n == 0 or n % 4 or n > MAX_SHADER)(files[h].stat().st_size)]
    orphans = len((files.keys() | archived.keys()) - set(want))
    if orphans:
        print(f"pack_shaders: {orphans} shaders (loose or archived) have no translated row in results.tsv and stay out (the runtime "
              f"never asks for them)", file=sys.stderr)
    if skipped:
        print(f"pack_shaders: {skipped} entries of the source archive have an offset or size the runtime refuses and are skipped",
              file=sys.stderr)
    if missing:
        where = f"its {adir.name}/ holds no NNNNNN.pack segment" if adir.is_dir() else f"there is no {adir.name}/ beside it"
        hint = ("copy the shader cache again with Recompia closed, or press Play once more in Recompia so it translates them"
                if segments(adir) else
                f"{where}: if Recompia's Settings > Shader files says Packed or Partly packed, copy the whole "
                f"shader_cache/ folder (spirv/ and {adir.name}/); else press Play once more in Recompia so it translates them")
        sys.exit(f"pack_shaders: results.tsv lists {len(missing)} translated shaders that are neither a loose file in {spirv} nor in "
                 f"the shader archive beside it (first: {', '.join(missing[:5])}): {hint}")
    if bad:
        sys.exit(f"pack_shaders: {len(bad)} translated shaders have a loose file that is empty, not whole 32-bit words or over 64 MiB "
                 f"(first: {', '.join(bad[:5])}): translate them again, then pack")
    return [(h, files[h] if h in files else archived[h]) for h in want]


def find(spirv: Path, results: Path) -> list:
    """(hash, source) of every translated shader of the table `results` in the cache `spirv`, with what was found said on stderr."""
    ok, other = translated(results)
    if other:
        print(f"pack_shaders: results.tsv has {len(other)} shaders whose translation failed (no shader to pack)", file=sys.stderr)
    if not ok:
        sys.exit("pack_shaders: results.tsv lists no translated shader")
    shaders = locate(spirv, ok)
    n_loose = sum(isinstance(src, Path) for _, src in shaders)
    print(f"pack_shaders: {len(shaders)} translated shaders: {n_loose} loose files, {len(shaders) - n_loose} from the shader "
          f"archive beside {spirv.name}/", file=sys.stderr)
    return shaders


def size_of(src) -> int:
    return src.stat().st_size if isinstance(src, Path) else src.usize


def read_shader(h: str, src) -> bytes:
    """The shader's SPIR-V from its source. An archived frame that does not decompress to its size raises Damaged."""
    if isinstance(src, Path):
        return src.read_bytes()
    with src.seg.open("rb") as f:
        f.seek(src.offset)
        frame = f.read(src.csize)
    try:
        raw = zstd.decompress(frame) if len(frame) == src.csize else b""
    except zstd.ZstdError:
        raw = b""
    if len(raw) != src.usize:
        raise Damaged(f"shader {h} in the shader archive's segment {src.seg} does not decompress to its {src.usize} bytes: copy the "
                      f"shader cache again; if Recompia's own copy is damaged too, set its shaders up again there")
    return raw


def write_segment(dest: Path, items: list, pool: ThreadPoolExecutor) -> tuple:
    """Writes items (hash, source) as dest; returns (bytes on disk, SPIR-V bytes). Read back and compared before the rename."""
    raws = list(pool.map(lambda it: read_shader(*it), items))
    frames = list(pool.map(lambda raw: zstd.compress(raw, level=LEVEL), raws))
    tmp = dest.with_name(dest.name + ".tmp")
    off = HEADER.size
    index = bytearray()
    with tmp.open("wb") as f:
        f.write(b"\0" * HEADER.size)
        for (h, _), raw, frame in zip(items, raws, frames):
            f.write(frame)
            index += ENTRY.pack(h.encode("ascii"), 0, off, len(frame), len(raw))
            off += len(frame)
        f.write(index)
        f.seek(0)
        f.write(HEADER.pack(MAGIC, VERSION, len(items), off, 0))
        f.flush()
        os.fsync(f.fileno())
    data = tmp.read_bytes()   # the segment as the runtime will read it
    magic, version, count, index_at, _ = HEADER.unpack_from(data, 0)
    if magic != MAGIC or version != VERSION or count != len(items) or index_at + count * ENTRY.size != len(data):
        sys.exit(f"pack_shaders: {tmp} reads back with a wrong header")
    for i, ((h, _), raw) in enumerate(zip(items, raws)):
        eh, _, eoff, csize, usize = ENTRY.unpack_from(data, index_at + i * ENTRY.size)
        if eh != h.encode("ascii") or usize != len(raw) or zstd.decompress(data[eoff:eoff + csize]) != raw:
            sys.exit(f"pack_shaders: {tmp}: shader {h} reads back wrong")
    os.replace(tmp, dest)
    return len(data), sum(len(r) for r in raws)


def run_checker(checker: Path, cache: Path, reference: Path, hashes: list) -> tuple:
    """The runtime's shader cache must serve each of `hashes` from the archive of `cache`, equal to reference/<hash>.spv byte for byte.
    Run from a folder with no shader_order.txt (no preload). Returns (shaders both caches refuse, the first of them named): refusals
    are added up over every run by check(); any other failure stops here."""
    with tempfile.TemporaryDirectory() as empty:
        listing = Path(empty) / "packed.txt"
        listing.write_text("".join(h + "\n" for h in hashes))
        r = subprocess.run([str(checker), str(cache), str(reference), str(listing)], cwd=empty, capture_output=True, text=True)
    sys.stderr.write(r.stderr[-4000:])
    print(f"pack_shaders: check: {r.stdout.strip()}")
    # the checker's summary counts the shaders both caches refuse, and its stderr names the first five ("shader <hash>: refused by
    # both caches ..."): SPIR-V that does not reflect against its results.tsv row, which no build of the game can use
    # A refusal is the only failure when every other shader was served byte for byte; anything else is the archive's fault.
    counts = re.match(r"shaders (\d+): (\d+) served from the archive byte for byte, (\d+) refused by both caches", r.stdout)
    if r.returncode and counts and int(counts[3]) and int(counts[2]) + int(counts[3]) == len(hashes):
        return int(counts[3]), re.findall(r"^shader ([0-9A-Fa-f]{16}): refused by both caches", r.stderr, re.M)
    if r.returncode:
        sys.exit("pack_shaders: the runtime's shader cache does not serve every packed shader from the archive byte for byte")
    if not r.stdout.startswith(f"shaders {len(hashes)}: {len(hashes)} served from the archive byte for byte"):
        sys.exit(f"pack_shaders: the check counted other shaders than the {len(hashes)} given")
    return 0, []


def refusals_exit(refused: int, named: list) -> None:
    """Stops, once every run of the checker is done, with the refused shaders of all of them: their count and the first five named."""
    sys.exit(f"pack_shaders: the runtime refuses {refused} translated shaders (first: {', '.join(named[:5]) or '-'}): Recompia's "
             f"translation of each is unusable (its SPIR-V does not reflect, or does not match its results.tsv row), so the game "
             f"cannot draw with it on a computer either. To translate them again in Recompia, delete the shader_cache/ folder in "
             f"its Install folder, press Set up, then Play once, and copy the folder again; if the same shaders are refused "
             f"again, report these hashes")


def check(checker: Path, cache: Path, spirv: Path, shaders: list, work: Path, pool: ThreadPoolExecutor) -> None:
    """Every packed shader through the runtime's shader cache, against the source's own bytes: the loose ones against the source
    folder, the archived ones against a fresh read of the source archive, CHECK_RAW of them at a time. Shaders the runtime refuses
    are added up over every run and stop the check once, at the end."""
    refused, named = 0, []
    loose = [h for h, src in shaders if isinstance(src, Path)]
    if loose:
        n, first = run_checker(checker, cache, spirv, loose)
        refused, named = refused + n, named + first
    archived = [(h, src) for h, src in shaders if not isinstance(src, Path)]
    if not archived:
        if refused:
            refusals_exit(refused, named)
        return
    ref = work / "spirv"   # no spirv.archive/ beside it: the reference cache serves loose files only
    try:
        ref.mkdir(parents=True)
        try:
            os.link(cache / "results.tsv", ref / "results.tsv")   # the reference cache opens only with a results.tsv
        except OSError:
            shutil.copy2(cache / "results.tsv", ref / "results.tsv")
        start = 0
        while start < len(archived):
            end, raw = start, 0
            while end < len(archived) and (end == start or raw + archived[end][1].usize <= CHECK_RAW):
                raw += archived[end][1].usize
                end += 1
            chunk = archived[start:end]
            list(pool.map(lambda it: (ref / f"{it[0]}.spv").write_bytes(read_shader(*it)), chunk))
            n, first = run_checker(checker, cache, ref, [h for h, _ in chunk])
            refused, named = refused + n, named + first
            for h, _ in chunk:
                (ref / f"{h}.spv").unlink()
            start = end
        if refused:
            refusals_exit(refused, named)
    except BaseException:
        # a failed check, a damaged frame or Ctrl+C: the reference files (up to CHECK_RAW) go, as far as they can, and the error stands
        shutil.rmtree(work, ignore_errors=True)
        raise
    shutil.rmtree(work)   # strict: part/ is renamed to shader_cache/ next, and must not carry check/ into it


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--spirv", type=Path, required=True,
                    help="the launcher's shader_cache/spirv/ folder (results.tsv, loose shaders if any); its spirv.archive/ beside it "
                         "is read too")
    ap.add_argument("--out", type=Path, help="the folder the title's shader_cache/ goes in (in the work folder)")
    ap.add_argument("--checker", type=Path, help="nxrt_shader_archive_check from a desktop build of runtime/")
    ap.add_argument("--threads", type=int, default=min(16, os.cpu_count() or 4))
    ap.add_argument("--check-only", action="store_true",
                    help="only find every translated shader in the source (loose or archived) and stop; writes nothing")
    a = ap.parse_args()
    if not a.check_only and (a.out is None or a.checker is None):
        ap.error("--out and --checker are needed (or --check-only)")
    spirv = a.spirv.resolve()
    results = spirv / "results.tsv"
    if not results.is_file():
        sys.exit(f"pack_shaders: {spirv} has no results.tsv: give the spirv/ folder of a translated shader cache")
    if a.check_only:
        try:
            shaders = find(spirv, results)
        except Damaged as e:
            sys.exit(f"pack_shaders: {e}")
        print(f"pack_shaders: every one of the {len(shaders)} translated shaders is in {spirv} or the shader archive beside it")
        return 0
    out = a.out.absolute()
    if out.resolve() == ROOT or ROOT in out.resolve().parents:
        sys.exit("pack_shaders: the archive is game data: write it outside the repository")
    final = out / "shader_cache"
    part = out / "shader_cache.part"
    for p in (final, part):   # before anything below removes p or asks for it to be removed
        for src in (spirv, spirv.with_name(spirv.name + ".archive")):
            if src == p.resolve() or p.resolve() in src.parents:
                sys.exit(f"pack_shaders: the source {src} is inside {p}: choose another --out")
    if final.exists():
        sys.exit(f"pack_shaders: {final} exists: remove it to write a new archive")
    if part.exists():
        shutil.rmtree(part)   # an earlier run's unfinished output: never used
    cache = part / "spirv"
    archive = part / "spirv.archive"
    cache.mkdir(parents=True)
    archive.mkdir()

    # The table is copied before the folder is listed and the archive's indexes read: a shader file is moved in before its row is
    # appended (launcher shaders.rs, commit_stage), so every row of the copy names a shader the listing below can see; a shader
    # translated after the copy has no row in it and stays out.
    shutil.copy2(results, cache / "results.tsv")
    try:
        shaders = find(spirv, cache / "results.tsv")
        disk = raw = 0
        seg = 0
        batch, batch_raw = [], 0
        with ThreadPoolExecutor(max_workers=max(1, a.threads)) as pool:
            def flush():
                nonlocal seg, disk, raw, batch, batch_raw
                if not batch:
                    return
                seg += 1
                d, r = write_segment(archive / f"{seg:06}.pack", batch, pool)
                disk += d
                raw += r
                print(f"pack_shaders: segment {seg:06}: {len(batch)} shaders, {r >> 20} MiB in {d >> 20} MiB", file=sys.stderr)
                batch, batch_raw = [], 0
            for h, src in shaders:
                batch.append((h, src))
                batch_raw += size_of(src)
                if batch_raw >= SEGMENT_RAW or len(batch) >= SEGMENT_MAX:
                    flush()
            flush()
            print(f"pack_shaders: {len(shaders)} shaders, {raw / 2**30:.2f} GiB of SPIR-V in {disk / 2**30:.2f} GiB ({seg} segments)",
                  file=sys.stderr)
            # through the runtime's own shader cache, for exactly the packed shaders
            check(a.checker.resolve(), cache, spirv, shaders, part / "check", pool)
    except Damaged as e:
        sys.exit(f"pack_shaders: {e}")
    os.replace(part, final)
    print(f"pack_shaders: {final} is complete")
    return 0


if __name__ == "__main__":
    sys.exit(main())
