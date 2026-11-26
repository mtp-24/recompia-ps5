#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# The benchmark's windows ([bench], runtime/src/diag/bench.cpp) of one run's log, each with the scripted run's mark that was current at
# the window's middle (a `script: <text>` line: the test tooling's @log, e.g. tools/ps5/pan_script.py's `pan: 2 out (warm)`), and a
# summary per kind of mark (its numbers left out: `pan: # out (warm)`), so the cold first turn of the pan stress run reads against the
# warm ones. Reads a PS5 kernel log or a desktop log: both have the runtime's `[ seconds L tN tag] text` lines.
#
# usage: python3 -I tools/ps5/bench_marks.py <log> [--marks REGEX]   (REGEX picks the marks; default: every script line)
import argparse, re, statistics, sys

LINE = re.compile(r'\[\s*([\d.]+) [A-Z] t\d+ [^\]]*\] (.*)$')
WINDOW = re.compile(r'bench: window (\d+) \(([\d.]+)-([\d.]+) s\): (\d+) frames, ([\d.]+) fps; frame ms p50 [\d.]+ p95 [\d.]+ p99 ([\d.]+) max ([\d.]+)')
FIELDS = {
    'replay': r'render replay ([\d.]+)', 'submit': r'render replay [\d.]+ \(gpu slot wait [\d.]+, submit ([\d.]+)',
    'game': r'game thread ([\d.]+)', 'sysw': r'system-call waits ([\d.]+)', 'gpu': r'gpu busy ([\d.]+)',
    'missed': r'refreshes missed (-?\d+)',
}
GROWTH = {'draws': 'nvn.cnt.draws', 'submits': 'nvn.cnt.submits', 'dsets': 'nvn.cnt.descriptor_sets', 'binds': 'nvn.cnt.pipeline_binds',
          'pipes': 'nvn.pipelines_created',
          'texs': 'nvn.textures_created', 'uploads': 'nvn.texture_uploads', 'staged': 'nvn.texprep.staged_bytes_total',
          'lazy': 'os.vm.lazy_faults'}
PER_FRAME = ('draws', 'submits', 'dsets', 'binds')


def parse(path, keep):
    marks, wins = [], []
    for raw in open(path, errors='replace'):
        m = LINE.search(raw)
        if not m:
            continue
        t, text = float(m.group(1)), m.group(2)
        if text.startswith('script: '):
            mark = text[len('script: '):].strip()
            if keep.search(mark) and not mark.startswith('SOFT-TIMEOUT'):   # the runner's own notes are no marks
                marks.append((t, mark))
            continue
        w = WINDOW.search(text)
        if not w:
            continue
        n, a, b, frames, fps, p99, mx = w.groups()
        row = {'n': int(n), 'end': t, 'len': float(b) - float(a), 'frames': int(frames), 'fps': float(fps), 'p99': float(p99), 'max': float(mx)}
        for k, rx in FIELDS.items():
            f = re.search(rx, text)
            row[k] = float(f.group(1)) if f else None
        for k, g in GROWTH.items():
            f = re.search(r'; ' + re.escape(g) + r' \+(-?\d+)', text)
            v = int(f.group(1)) if f else 0
            row[k] = v / max(1, row['frames']) if k in PER_FRAME else v
        row['staged'] = row['staged'] / 2 ** 20
        th = re.search(r'other threads \d+ \(([^)]*)\)', text)
        row['threads'] = ', '.join(th.group(1).split(', ')[:3]) if th else ''
        wins.append(row)
    for w in wins:   # the mark current at the window's middle
        mid = w['end'] - w['len'] / 2
        w['mark'] = next((mk for t, mk in reversed(marks) if t <= mid), '(before the first mark)')
    return wins


def fmt(v, spec):
    return '-' if v is None else format(v, spec)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('log')
    ap.add_argument('--marks', default='.')
    a = ap.parse_args()
    wins = parse(a.log, re.compile(a.marks))
    if not wins:
        sys.exit('bench_marks: no benchmark windows in ' + a.log)
    cols = ('win', 'fps', 'p99', 'max', 'missed', 'draws/f', 'submits/f', 'dsets/f', 'binds/f', 'replay', 'submit', 'game', 'sysw', 'gpu',
            'pipes+', 'texs+', 'uploads+', 'MiB+', 'lazy+')
    print('\t'.join(cols) + '\tmark\ttop threads (ms/s)')
    for w in wins:
        print('\t'.join([str(w['n']), fmt(w['fps'], '.1f'), fmt(w['p99'], '.1f'), fmt(w['max'], '.1f'), fmt(w['missed'], '.0f'),
                         fmt(w['draws'], '.0f'), fmt(w['submits'], '.1f'), fmt(w['dsets'], '.0f'), fmt(w['binds'], '.0f'),
                         fmt(w['replay'], '.2f'), fmt(w['submit'], '.2f'),
                         fmt(w['game'], '.2f'), fmt(w['sysw'], '.2f'), fmt(w['gpu'], '.2f'), str(w['pipes']), str(w['texs']),
                         str(w['uploads']), fmt(w['staged'], '.1f'), str(w['lazy']), w['mark'], w['threads']]))
    print('\nby kind of mark (means over its windows; missed and the growth are sums)')
    kinds = {}
    for w in wins:
        kinds.setdefault(re.sub(r'\d+', '#', w['mark']), []).append(w)
    for kind, ws in kinds.items():
        mean = lambda k: statistics.mean(w[k] for w in ws if w[k] is not None) if any(w[k] is not None for w in ws) else None
        total = lambda k: sum(w[k] or 0 for w in ws)
        missed = fmt(total('missed'), '.0f') if any(w['missed'] is not None for w in ws) else '-'
        print('%-32s windows %3d  fps %s  missed %s  draws/f %s  dsets/f %s  binds/f %s  replay %s  submit %s  game %s  sysw %s  gpu %s  '
              'pipes+ %d  texs+ %d  uploads+ %d  MiB+ %.1f  lazy+ %d' % (
                  kind, len(ws), fmt(mean('fps'), '.1f'), missed, fmt(mean('draws'), '.0f'), fmt(mean('dsets'), '.0f'),
                  fmt(mean('binds'), '.0f'), fmt(mean('replay'), '.2f'), fmt(mean('submit'), '.2f'), fmt(mean('game'), '.2f'),
                  fmt(mean('sysw'), '.2f'), fmt(mean('gpu'), '.2f'), total('pipes'), total('texs'), total('uploads'), total('staged'),
                  total('lazy')))


if __name__ == '__main__':
    main()
