#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Static texture census of a KTGL RomFS (the game's motor_asset_re RDB data and the LINKDATA pair): every G1T texture ('GT1G' container,
IDRK type KTID 0xafbec60c) by format code, with counts, texel counts and bytes, and the format each code is.

    python3 -I tools/ps5/romfs_textures.py --romfs <romfs> [--out <summary.json>] [--jobs 6]

G1T as found here (little-endian; versions 0600 and 1600 seen): 'GT1G' <4 version digits>, u32 file size, u32 table offset, u32 texture count, u32 platform, u32 extra;
at the table offset one u32 offset per texture (from the table). A texture: u8 (mips << 4 | z), u8 format, u8 (log2 height << 4 | log2
width), u8 depth/array, u32 flags, then an extension block (u32 size, size bytes in all) when present, then the data.
The data size of a texture is the distance to the next texture (or the end of the container) less its headers; bits per texel =
data bits / texels over its mip chain (arrays and cube faces divide it evenly and show as a multiple).

Which format a code is: the bits per texel pick the family ('bpp_family': 4 is BC1/BC4-class, 8 is BC2/3/5/6H/7 or ASTC 4x4, ...;
texels ignore block rounding of mip tails and padding, so small textures read high, and arrays and cube faces show as multiples). A
block at 8 bpp could be BC7 or ASTC 4x4, so the first blocks of each texture (inside its data) are tested ('bc7_test'): BC7's first byte
is never 0 in a block that is not all zeros (mode 8 is reserved), and its mode (the lowest set bit of byte 0) spreads over modes 0-7;
ASTC marks void-extent blocks with low 9 bits 0x1FC. (Byte 0 = 0 is common in BC3 and BC4/BC5 too: an alpha or red endpoint of 0.) All-zero blocks (blank texels) say nothing and are
skipped. The test reports counts and the mode histogram; the run-time log line "census: first texture of format" names the NVN format.
Coverage: index records in root.rdb / system.rdb name every asset; the data keys found are compared with them ('index_missing').
Data is read only; nothing is written but --out.
"""
import argparse
import collections
import json
import mmap
import os
import struct
import sys
from concurrent.futures import ProcessPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', 'shaders', 'ampere'))
import extract_corpus as ec   # noqa: E402  (the RDB/IDRK reader)

G1T_TYPE = 0xafbec60c
MAGIC = b'GT1G'


def texels(w, h, mips):
    n = 0
    for m in range(max(1, mips)):
        n += max(1, w >> m) * max(1, h >> m)
    return n


def parse_g1t(g):
    """-> list of dicts (format, w, h, mips, depth, flags, ext, data_bytes, first block bytes)."""
    if len(g) < 0x1c or g[:4] != MAGIC:
        return None
    size, toff, count = struct.unpack_from('<3I', g, 8)
    if toff + 4 * count > len(g) or count > 4096:
        return None
    offs = [toff + struct.unpack_from('<I', g, toff + 4 * i)[0] for i in range(count)]
    ends = offs[1:] + [min(size, len(g))]
    out = []
    for o, e in zip(offs, ends):
        if o + 8 > len(g) or e <= o:
            out.append(None)          # counted as dropped
            continue
        b0, fmt, b2, b3 = g[o], g[o + 1], g[o + 2], g[o + 3]
        flags, = struct.unpack_from('<I', g, o + 4)
        hdr = 8
        ext = 0
        if flags & 0x10000000 and o + 12 <= len(g):      # the extension block (u32 size first) follows the 8-byte header
            ext, = struct.unpack_from('<I', g, o + 8)
            if ext < 4 or o + 8 + ext > e:
                out.append(None)      # an extension that does not fit: counted as dropped
                continue
            hdr += ext
        w, h = 1 << (b2 & 15), 1 << (b2 >> 4)
        if ext >= 0x14 and o + 8 + 0x14 <= len(g):      # the extension can carry the real (not power-of-two) size
            rw, rh = struct.unpack_from('<2I', g, o + 8 + 0x0c)
            if 0 < rw <= 16384 and 0 < rh <= 16384:
                w, h = rw, rh
        data = e - o - hdr
        out.append({'format': fmt, 'w': w, 'h': h, 'mips': b0 >> 4, 'z': b0 & 15, 'depth': b3, 'flags': flags, 'ext': ext,
                    'data': max(0, data), 'blocks': bytes(g[o + hdr:min(e, o + hdr + 16 * 64)])})
    return out


def scan_file(path):
    res = []
    try:
        with open(path, 'rb') as fh:
            if os.path.getsize(path) < 0x30:
                return res
            d = mmap.mmap(fh.fileno(), 0, access=mmap.ACCESS_READ)
            idrk = d[:8] == ec.IDRK or d.find(ec.IDRK, 0, 1 << 20) >= 0
            if idrk:
                for o, a, b, usz, fk, tk, fl in ec.entries(d):
                    if tk != G1T_TYPE:
                        continue
                    if fl & 0x20000:      # an index record (root.rdb / system.rdb) naming data stored in an .fdata file: no texture here
                        res.append({'ref': fk})
                        continue
                    res.append({'key': fk})
                    try:
                        g = ec.inflate(d, a, b, fl)
                    except Exception:
                        res.append({'error': 'inflate', 'file': path})
                        continue
                    ts = parse_g1t(g)
                    if ts is None:
                        res.append({'error': 'not a G1T container', 'file': path})
                        continue
                    for t in ts:
                        if t is None:
                            res.append({'error': 'texture with no data', 'file': path})
                            continue
                        t['src'] = 'rdb'
                        res.append(t)
            else:
                # loose data (LINKDATA): containers stored as they are
                o = d.find(MAGIC)
                while o >= 0:
                    if d[o + 4:o + 8].isdigit():
                        size, = struct.unpack_from('<I', d, o + 8)
                        if 0x1c < size <= len(d) - o:
                            for t in parse_g1t(bytes(d[o:o + size])) or []:
                                if t is None:
                                    res.append({'error': 'texture with no data', 'file': path})
                                    continue
                                t['src'] = 'loose'
                                res.append(t)
                            o = d.find(MAGIC, o + size)
                            continue
                    o = d.find(MAGIC, o + 4)
    except OSError as e:
        res.append({'error': str(e), 'file': path})
    for t in res:
        b = t.pop('blocks', b'')
        if 'format' in t:
            # BC7 test over the first blocks that are not all zeros: byte 0 == 0 never happens in such a BC7 block
            blocks = [b[16 * i:16 * i + 16] for i in range(len(b) // 16)]
            blocks = [x for x in blocks if any(x)]
            t['nblocks'] = len(blocks)
            t['b0_zero'] = sum(1 for x in blocks if x[0] == 0)
            t['astc_void'] = sum(1 for x in blocks if (x[0] | (x[1] << 8)) & 0x1ff == 0x1fc)
            t['modes'] = collections.Counter((x[0] & -x[0]).bit_length() - 1 for x in blocks if x[0])
    return res


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--romfs', required=True)
    ap.add_argument('--out')
    ap.add_argument('--jobs', type=int, default=6)
    a = ap.parse_args()
    files = sorted(os.path.join(dp, f) for dp, _, fs in os.walk(a.romfs) for f in fs if not f.endswith(('.webm', '.rdx', '.IDX')))
    per = collections.defaultdict(lambda: {'count': 0, 'bytes': 0, 'texels': 0, 'bpp': collections.Counter(), 'b0_zero': 0, 'nblocks': 0,
                                           'astc_void': 0, 'modes': collections.Counter(), 'dims': collections.Counter(), 'src': collections.Counter()})
    errors = 0
    index_keys, data_keys = set(), set()
    with ProcessPoolExecutor(a.jobs) as ex:
        for res in ex.map(scan_file, files):
            for t in res:
                if 'ref' in t:
                    index_keys.add(t['ref'])
                    continue
                if 'key' in t:
                    data_keys.add(t['key'])
                    continue
                if 'error' in t:
                    errors += 1
                    continue
                p = per[t['format']]
                p['count'] += 1
                p['bytes'] += t['data']
                tx = texels(t['w'], t['h'], t['mips'])
                p['texels'] += tx
                if tx:
                    p['bpp'][round(t['data'] * 8 / tx, 1)] += 1
                p['b0_zero'] += t['b0_zero']
                p['nblocks'] += t['nblocks']
                p['astc_void'] += t['astc_void']
                p['modes'].update(t['modes'])
                p['dims'][(t['w'], t['h'])] += 1
                p['src'][t['src']] += 1
    total = sum(p['bytes'] for p in per.values())
    rows = []
    for fmt, p in sorted(per.items(), key=lambda kv: -kv[1]['bytes']):
        bpp, _ = p['bpp'].most_common(1)[0] if p['bpp'] else (0, 0)
        # bits per texel at the most common shape; arrays and cubes show as multiples, so take the smallest frequent value too
        small = min((v for v, c in p['bpp'].items() if c >= max(1, p['count'] // 20)), default=bpp)
        fam = {4.0: '4 bpp block (BC1 / BC4 class)', 8.0: '8 bpp block (BC2/3/5/6H/7 or ASTC 4x4)', 16.0: '16 bpp (RG8 / R16 / RGB565 class)',
               32.0: '32 bpp (RGBA8 class)', 64.0: '64 bpp (RGBA16F class)', 128.0: '128 bpp (RGBA32F)'}.get(small, '%.2f bpp' % small)
        test = None
        if small == 8.0 and p['nblocks']:
            test = {'blocks_tested': p['nblocks'], 'byte0_zero': p['b0_zero'], 'byte0_zero_share': p['b0_zero'] / p['nblocks'],
                    'astc_void_extent_pattern': p['astc_void'], 'bc7_modes': {str(k): v for k, v in sorted(p['modes'].items())}}
        rows.append({'format_code': '0x%02x' % fmt, 'count': p['count'], 'bytes': p['bytes'], 'share': p['bytes'] / total if total else 0,
                     'texels': p['texels'], 'bpp_common': bpp, 'bpp_family': fam, 'bc7_test': test,
                     'bpp_hist': {str(k): v for k, v in p['bpp'].most_common(6)},
                     'top_dims': ['%dx%d:%d' % (w, h, c) for (w, h), c in p['dims'].most_common(4)], 'source': dict(p['src'])})
    s = {'textures': sum(p['count'] for p in per.values()), 'bytes': total, 'index_records': len(index_keys), 'containers': len(data_keys),
         'index_missing': len(index_keys - data_keys), 'data_not_indexed': len(data_keys - index_keys), 'errors': errors, 'formats': rows}
    print(json.dumps(s, indent=1))
    if a.out:
        json.dump(s, open(a.out, 'w'), indent=1)


if __name__ == '__main__':
    main()
