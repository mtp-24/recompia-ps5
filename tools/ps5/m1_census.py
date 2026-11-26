#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""M1 memory census (docs/ps5/DESIGN.md section 2.6): reads the soak file of a run ([diag] soak_csv, one JSON line every soak_interval_s)
with the census gauges and prints the kill criterion over the run, its peak and its trend.

    python3 -I tools/ps5/m1_census.py --soak <soak.jsonl> [--log <run log>] [--trace <trace.jsonl>] [--out <dir>] [--budget-gib 9.5]

Per sample (bytes; gauges from runtime/src/mem/census.cpp, gfx/vk_device.cpp, mem/write_watch.cpp, os/os_posix_mem.cpp):
  guest_out   census.guest_resident - census.guest_resident_pools   touched guest pages outside the NVN pools
  pool_imp    census.pool_imported                                 the union of the imported pool ranges (backed in full on the PS5)
  pool_extra  census.guest_resident_pools - census.guest_resident_imported   touched pool pages outside every import
  tex         census.img.astc_as_bc7_bytes + bc_bytes + plain_bytes  texture images as a GPU without ASTC holds them
  rt          census.img.target_bytes                              render targets (depth, compressible/display, or GPU-written)
  other       census.img.other_bytes                               the runtime's own images
  buffers     vma.alloc_mb - every census image                    Vulkan buffers from VMA (staging, pool-copy shadows, the runtime's own)
  criterion   guest_out + pool_imp + tex + rt                      PLAN's M1 sum
  criterion_64k / wide_64k   the same with the guest pages outside pools counted in 64 KiB units (census.guest_outside_pools_64k: a
              unit counts when any touched 16 KiB page in it lies outside the pools), the granule the PS5 maps direct memory in. An upper
              bound: a unit shared with pool pages also counts in pool_imp (at most 48 KiB per pool or import edge)
  eager       mem.heap_committed + guest pages outside the heap + tex + rt   the same if the heap is backed in full when committed (no lazy
              backing, PLAN section 1.2 lever 4): the pools are inside the heap, so their imports are inside the committed part
  wide        criterion + pool_extra + other + buffers             the same with everything else the census sees
A soak file without the census gauges (or with a failed scan, -1) is refused rather than read as zeros.
The window starts at the first --start-marker line of --log (default "script: m1: iteration 0") (the save is loaded), else at the first sample. The log's clock starts
at the runtime's start and the soak clock at the sampler's, a fraction of a second later: the window may begin one sample early.
--out writes summary.json, samples.tsv and the graphs (PNG, matplotlib) there.
"""
import argparse
import json
import math
import os
import re
import sys

GIB = float(1 << 30)
MIB = float(1 << 20)


def load_soak(path):
    rows = []
    for line in open(path, encoding='utf-8'):
        line = line.strip()
        if line:
            try:
                rows.append(json.loads(line))
            except ValueError:
                pass      # a line cut by the end of the run
    return rows


def g(r, k):
    v = r.get(k, 0)
    return v if v is not None and v >= 0 else 0


def derive(r):
    d = {'t': r['t'], 'frame': r.get('frame', 0), 'presented': r.get('win_frames', 0)}
    d['guest_out'] = g(r, 'census.guest_resident') - g(r, 'census.guest_resident_pools')
    d['guest_pools'] = g(r, 'census.guest_resident_pools')
    d['pool_imp'] = g(r, 'census.pool_imported')
    d['pool_imp_sum'] = g(r, 'census.pool_imported_sum')
    d['pool_bytes'] = g(r, 'census.pool_bytes')
    d['pool_extra'] = max(0, g(r, 'census.guest_resident_pools') - g(r, 'census.guest_resident_imported'))
    d['astc'] = g(r, 'census.img.astc_bytes')
    d['astc_bc7'] = g(r, 'census.img.astc_as_bc7_bytes')
    d['bc'] = g(r, 'census.img.bc_bytes')
    d['plain'] = g(r, 'census.img.plain_bytes')
    d['tex'] = d['astc_bc7'] + d['bc'] + d['plain']
    d['tex_host'] = d['astc'] + d['bc'] + d['plain']
    d['rt'] = g(r, 'census.img.target_bytes')
    d['other'] = g(r, 'census.img.other_bytes')
    imgs = sum(g(r, 'census.img.%s_bytes' % k) for k in ('astc', 'bc', 'plain', 'target', 'other'))
    d['buffers'] = max(0, g(r, 'vma.alloc_mb') * (1 << 20) - imgs)
    d['criterion'] = d['guest_out'] + d['pool_imp'] + d['tex'] + d['rt']
    d['wide'] = d['criterion'] + d['pool_extra'] + d['other'] + d['buffers']
    o64 = r.get('census.guest_outside_pools_64k')
    d['guest_out_64k'] = o64 if o64 is not None and o64 >= 0 else None
    d['heap_64k'] = r.get('census.guest_resident_heap_64k')
    d['resident_64k'] = r.get('census.guest_resident_64k')
    d['criterion_64k'] = None if d['guest_out_64k'] is None else d['criterion'] - d['guest_out'] + d['guest_out_64k']
    d['wide_64k'] = None if d['guest_out_64k'] is None else d['wide'] - d['guest_out'] + d['guest_out_64k']
    d['tex_init'] = {k: r.get('census.tex_init.' + k) for k in ('astc', 'astc_bytes', 'bc', 'bc_bytes', 'other', 'other_bytes')}
    d['eager'] = g(r, 'mem.heap_committed') + max(0, g(r, 'census.guest_resident') - g(r, 'census.guest_resident_heap')) + d['tex'] + d['rt']
    d['footprint'] = g(r, 'census.footprint')
    d['footprint_peak'] = g(r, 'census.footprint_peak')
    d['resident_peak'] = g(r, 'census.resident_peak')
    d['heap_committed'] = g(r, 'mem.heap_committed')
    d['guest_stack'] = g(r, 'census.guest_resident_stack')
    d['guest_kernel'] = g(r, 'census.guest_resident_kernel')
    d['host_threads'] = g(r, 'census.host_threads')
    d['guest_threads'] = g(r, 'kernel.threads')
    d['host_stack_reserved'] = g(r, 'census.host_stack_reserved')
    d['host_stack_resident'] = g(r, 'census.host_stack_resident')
    d['ww_ro'] = g(r, 'mem.ww.prot_ro_calls')
    d['ww_rw'] = g(r, 'mem.ww.prot_rw_calls')
    d['ww_faults'] = g(r, 'mem.ww.faults')
    d['mprotect'] = g(r, 'os.mprotect_calls')
    d['shaders_loaded'] = g(r, 'nvn.shaders.loaded')
    d['shaders_missing'] = g(r, 'nvn.shaders.missing')
    d['programs_seen'] = g(r, 'nvn.gpl.programs_seen')
    d['images'] = {k: g(r, 'census.img.%s_count' % k) for k in ('astc', 'bc', 'plain', 'target', 'other')}
    d['scan_us'] = g(r, 'census.scan_us')
    d['scan_skipped'] = g(r, 'census.scan_skipped')
    d['vma_mb'] = g(r, 'vma.alloc_mb')
    # what the macOS footprint holds besides the guest pages and the Vulkan allocations: the runtime's own heap, code, stacks, driver state
    d['host_rest'] = d['footprint'] - g(r, 'census.guest_resident') - d['vma_mb'] * (1 << 20)
    return d


def start_time(log, marker='script: m1: iteration 0'):
    """Seconds since the start of the run at which the script began walking (the save is loaded), from the log's timestamps."""
    if not log or not os.path.isfile(log):
        return None
    for line in open(log, encoding='utf-8', errors='replace'):
        if marker in line:
            m = re.match(r'\[\s*([0-9.]+)', line)
            if m:
                return float(m.group(1))
    return None


def pool_mode(log):
    """The pool path the run took, from the back end's log line ('pool_copy off (...)' = host-pointer imports, no shadows)."""
    if not log or not os.path.isfile(log):
        return None
    for line in open(log, encoding='utf-8', errors='replace'):
        m = re.search(r'nvn\.pool: (pool_copy \S+ \([^)]*\)[^\n]*)', line)
        if m:
            return m.group(1).strip()
    return None


def fit(xs, ys):
    n = len(xs)
    if n < 2:
        return 0.0, ys[0] if ys else 0.0
    mx, my = sum(xs) / n, sum(ys) / n
    sxx = sum((x - mx) ** 2 for x in xs)
    if sxx == 0:
        return 0.0, my
    b = sum((x - mx) * (y - my) for x, y in zip(xs, ys)) / sxx
    return b, my - b * mx


def pct(vals, p):
    if not vals:
        return 0.0
    s = sorted(vals)
    return s[min(len(s) - 1, int(math.ceil(p * len(s))) - 1)]


def rates(rows):
    """Per presented frame over each sampling interval: protection calls of the write tracker, host mprotect calls, write faults. The
    soak line's win_frames counts the frames presented since the line before (its `frame` is the diag tick, which can run faster)."""
    out = []
    for a, b in zip(rows, rows[1:]):
        df = b['presented']
        if df <= 0:
            continue
        out.append({'t': b['t'], 'fps': df / max(1e-9, b['t'] - a['t']),
                    'ww_calls': (b['ww_ro'] + b['ww_rw'] - a['ww_ro'] - a['ww_rw']) / df,
                    'ww_arms': (b['ww_ro'] - a['ww_ro']) / df,
                    'mprotect': (b['mprotect'] - a['mprotect']) / df,
                    'faults': (b['ww_faults'] - a['ww_faults']) / df})
    return out


def coverage(trace):
    """Distance walked, the box the player covered and the 100-unit cells visited (from the test tooling's trace)."""
    if not trace or not os.path.isfile(trace):
        return None
    last = None
    dist = 0.0
    cells = set()
    lo, hi = [math.inf] * 3, [-math.inf] * 3
    for line in open(trace, encoding='utf-8', errors='replace'):
        try:
            d = json.loads(line)
        except ValueError:
            continue
        p = d.get('pos')
        if not p:
            continue
        if last is not None:
            step = math.dist(p, last)
            if step < 2000:      # a load moving the player is not walking
                dist += step
        last = p
        cells.add((int(p[0] // 100), int(p[2] // 100)))
        for i in range(3):
            lo[i] = min(lo[i], p[i])
            hi[i] = max(hi[i], p[i])
    if last is None:
        return None
    return {'distance': dist, 'cells_100': len(cells), 'box_min': lo, 'box_max': hi}


def graphs(win, rts, out, budget):
    try:
        import matplotlib
        matplotlib.use('Agg')
        import matplotlib.pyplot as plt
    except ImportError:
        print('matplotlib missing: no graphs', file=sys.stderr)
        return []
    t0 = win[0]['t']
    m = [(r['t'] - t0) / 60 for r in win]
    files = []
    fig, ax = plt.subplots(figsize=(10, 5.2))
    parts = [('guest_out', 'guest touched outside pools'), ('pool_imp', 'imported pool ranges'), ('tex', 'textures (ASTC as BC7)'),
             ('rt', 'render targets')]
    ax.stackplot(m, *[[r[k] / GIB for r in win] for k, _ in parts], labels=[n for _, n in parts], alpha=0.85)
    ax.plot(m, [r['wide'] / GIB for r in win], color='black', lw=1, ls='--', label='+ touched pool pages outside imports + runtime images')
    ax.plot(m, [r['footprint'] / GIB for r in win], color='grey', lw=1, label='macOS footprint (process)')
    ax.axhline(budget, color='red', lw=1.2, label='kill line %.1f GiB' % budget)
    ax.set_xlabel('minutes since the save loaded')
    ax.set_ylabel('GiB')
    ax.set_title('M1 criterion over the run')
    ax.legend(loc='lower right', fontsize=8)
    ax.grid(alpha=0.3)
    fig.tight_layout()
    f = os.path.join(out, 'm1-criterion.png')
    fig.savefig(f, dpi=110)
    plt.close(fig)
    files.append(f)
    if rts:
        fig, ax = plt.subplots(figsize=(10, 3.6))
        mm = [(r['t'] - t0) / 60 for r in rts]
        ax.plot(mm, [r['ww_calls'] for r in rts], label='write-tracker protection calls / frame')
        ax.plot(mm, [r['mprotect'] for r in rts], label='host mprotect calls / frame (tracker, commits, decommits)')
        ax.plot(mm, [r['faults'] for r in rts], label='write faults / frame')
        ax.set_xlabel('minutes since the save loaded')
        ax.set_ylabel('per frame (10 s mean)')
        ax.set_yscale('symlog', linthresh=1)
        ax.legend(fontsize=8)
        ax.grid(alpha=0.3)
        fig.tight_layout()
        f = os.path.join(out, 'm1-writewatch.png')
        fig.savefig(f, dpi=110)
        plt.close(fig)
        files.append(f)
    return files


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--soak', required=True)
    ap.add_argument('--log')
    ap.add_argument('--trace')
    ap.add_argument('--out')
    ap.add_argument('--budget-gib', type=float, default=9.5)
    ap.add_argument('--start-marker', default='script: m1: iteration 0', help='the log text that starts the window (the walk begins)')
    a = ap.parse_args()
    raw = [r for r in load_soak(a.soak) if 't' in r]
    need = ('census.guest_resident', 'census.guest_resident_pools', 'census.guest_resident_imported', 'census.pool_imported',
            'census.img.astc_bytes', 'census.img.astc_as_bc7_bytes', 'census.img.bc_bytes', 'census.img.plain_bytes', 'census.img.target_bytes',
            'vma.alloc_mb')
    t_start0 = start_time(a.log, a.start_marker)
    for r in raw:
        if t_start0 is not None and r['t'] < t_start0:
            continue
        bad = [k for k in need if k not in r or r[k] is None or r[k] < 0]
        if bad:
            sys.exit('sample at t=%.1f has no value for %s: not a census run, or the scan failed' % (r['t'], ', '.join(bad)))
    rows = [derive(r) for r in raw]
    if not rows:
        sys.exit('no samples in %s' % a.soak)
    t_start = t_start0
    win = [r for r in rows if t_start is None or r['t'] >= t_start]
    if not win:
        sys.exit('no samples after the start (%.1f s)' % t_start)
    peak = max(win, key=lambda r: r['criterion'])
    peak_wide = max(win, key=lambda r: r['wide'])
    t0 = win[0]['t']
    # trend: from 5 minutes in (past the first loads) to the end, criterion in GiB per hour
    tail = [r for r in win if r['t'] - t0 >= 300] or win
    slope, _ = fit([(r['t'] - t0) / 3600 for r in tail], [r['criterion'] / GIB for r in tail])
    slope_w, _ = fit([(r['t'] - t0) / 3600 for r in tail], [r['wide'] / GIB for r in tail])
    rts = rates(win)
    walk = [x for x in rts if x['fps'] > 5]
    astc = max(win, key=lambda r: r['astc'])
    s = {
        'samples': len(win), 'minutes': (win[-1]['t'] - t0) / 60, 'start_s': t0,
        'budget_gib': a.budget_gib,
        'pool_mode': pool_mode(a.log),
        'peak': {k: peak[k] for k in ('t', 'criterion', 'wide', 'guest_out', 'pool_imp', 'pool_extra', 'tex', 'tex_host', 'astc', 'astc_bc7',
                                       'bc', 'plain', 'rt', 'other', 'buffers', 'footprint')},
        'peak_minute': (peak['t'] - t0) / 60,
        'peak_wide_gib': peak_wide['wide'] / GIB, 'peak_wide_minute': (peak_wide['t'] - t0) / 60,
        'peak_eager_gib': max(r['eager'] for r in win) / GIB,
        'peak_criterion_64k_gib': max((r['criterion_64k'] for r in win if r['criterion_64k'] is not None), default=None),
        'peak_wide_64k_gib': max((r['wide_64k'] for r in win if r['wide_64k'] is not None), default=None),
        'peak_guest_out_64k_gib': max((r['guest_out_64k'] for r in win if r['guest_out_64k'] is not None), default=None),
        'peak_heap_64k_gib': max((r['heap_64k'] for r in win if r['heap_64k'] is not None and r['heap_64k'] >= 0), default=None),
        'peak_resident_64k_gib': max((r['resident_64k'] for r in win if r['resident_64k'] is not None and r['resident_64k'] >= 0), default=None),
        'tex_init_end': win[-1]['tex_init'],
        'end': {k: win[-1][k] for k in ('criterion', 'wide', 'guest_out', 'pool_imp', 'tex', 'rt', 'footprint')},
        'trend_gib_per_hour': slope, 'trend_wide_gib_per_hour': slope_w,
        'max': {k: max(r[k] for r in win) for k in ('guest_out', 'guest_pools', 'pool_imp', 'pool_imp_sum', 'pool_bytes', 'pool_extra', 'astc',
                                                     'astc_bc7', 'bc', 'plain', 'tex', 'rt', 'other', 'footprint', 'footprint_peak',
                                                     'resident_peak', 'heap_committed', 'guest_stack', 'guest_kernel', 'host_threads',
                                                     'guest_threads', 'host_stack_reserved', 'host_stack_resident', 'shaders_loaded',
                                                     'shaders_missing', 'programs_seen', 'scan_us', 'scan_skipped', 'vma_mb', 'host_rest',
                                                     'buffers')},
        'bc7_factor_at_astc_peak': (astc['astc_bc7'] / astc['astc']) if astc['astc'] else None,
        'images_end': win[-1]['images'],
        'writewatch_per_frame': {
            k: {'mean': sum(x[k] for x in walk) / len(walk) if walk else 0, 'p95': pct([x[k] for x in walk], 0.95),
                'max': max((x[k] for x in walk), default=0)} for k in ('ww_calls', 'ww_arms', 'mprotect', 'faults')},
        'fps_mean': sum(x['fps'] for x in walk) / len(walk) if walk else 0,
        'coverage': coverage(a.trace),
        'verdict': 'PASS' if peak['criterion'] / GIB <= a.budget_gib else 'FAIL',
    }
    for k in ('peak_criterion_64k_gib', 'peak_wide_64k_gib', 'peak_guest_out_64k_gib', 'peak_heap_64k_gib', 'peak_resident_64k_gib'):
        if s[k] is not None:
            s[k] /= GIB
    # The criterion counts imported pool ranges; with pool-copy shadows (or an unknown mode) it misses them, and a scan that could not look at
    # some memory undercounts: the verdict then says it is qualified.
    if not (s['pool_mode'] or '').startswith('pool_copy off'):
        s['verdict'] += ' (qualified: pool mode not host-pointer import or unknown; judge on wide: %.2f GiB)' % s['peak_wide_gib']
    if s['max']['scan_skipped'] > 0:
        s['verdict'] += ' (qualified: a scan skipped up to %.0f MiB)' % (s['max']['scan_skipped'] / MIB)
    # every 5 minutes, for the report's table
    table, nxt = [], 0.0
    for r in win:
        mnt = (r['t'] - t0) / 60
        if mnt >= nxt:
            table.append({'min': round(mnt, 1), **{k: round(r[k] / GIB, 3) for k in
                                                   ('criterion', 'wide', 'eager', 'guest_out', 'pool_imp', 'tex', 'rt', 'footprint')},
                          'guest_out_64k': None if r['guest_out_64k'] is None else round(r['guest_out_64k'] / GIB, 3)})
            nxt += 5.0
    s['table'] = table
    print(json.dumps(s, indent=1))
    if a.out:
        os.makedirs(a.out, exist_ok=True)
        json.dump(s, open(os.path.join(a.out, 'summary.json'), 'w'), indent=1)
        keys = ['t', 'frame', 'presented', 'criterion', 'wide', 'eager', 'criterion_64k', 'wide_64k', 'guest_out_64k', 'guest_out', 'guest_pools', 'pool_imp', 'pool_imp_sum', 'pool_extra', 'astc', 'astc_bc7', 'bc',
                'plain', 'rt', 'other', 'footprint', 'heap_committed', 'host_threads', 'guest_threads', 'ww_ro', 'ww_rw', 'ww_faults', 'mprotect',
                'shaders_loaded', 'shaders_missing']
        with open(os.path.join(a.out, 'samples.tsv'), 'w') as f:
            f.write('\t'.join(keys) + '\n')
            for r in win:
                f.write('\t'.join(str(r[k]) for k in keys) + '\n')
        for f in graphs(win, rts, a.out, a.budget_gib):
            print('wrote', f, file=sys.stderr)


if __name__ == '__main__':
    main()
