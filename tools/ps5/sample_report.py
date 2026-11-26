#!/usr/bin/env python3
"""Tables from the PS5 sampling profiler's output ([prof] sample_hz, runtime/src/diag/sampler.cpp), named with the link's unstripped ELF.

  python3 tools/ps5/sample_report.py prof_samples.folded --elf <build>/link/pie.elf [--thread NAME] [--label NAME] [--top N]

The file's frames are `eboot.bin!+0x<offset>` (the eboot's code: named from the ELF, whose .text starts at __dso_handle) or `0x<address>`
(libkernel, libc: named from the file's `# entry` lines when the pc lies within --window bytes of one). A leaf outside the eboot is a C
library or kernel call: `wait: <call>` for the blocking ones (umtx, condition waits, sleeps, yields), `lock: <call>`, `syscall: <call>` for
the rest (clock_gettime, read, write, ...), `outside eboot` when no entry is near. Per thread it prints:
  - the split: running in the eboot, each wait / lock / syscall leaf, outside the eboot, `[wait]` (a leaf the sampler saw on a syscall
    instruction that no entry names)
  - the flat table: leaf functions, samples, % of the thread
  - who makes the calls: for each wait / lock / syscall leaf, the eboot frames above it (the first is the return address the sampler read
    at sp: the stub keeps no frame)
  - the inclusive table: functions anywhere in the stack, samples, % of the thread (once per sample)
The ELF must be the one the eboot was linked from: the image's size in the file's `# image` line is checked against it.
"""
import argparse
import bisect
import collections
import os
import re
import shutil
import subprocess
import sys

WAIT = {'_umtx_op', 'nanosleep', 'usleep', 'sceKernelUsleep', 'pthread_cond_wait', 'pthread_cond_timedwait', 'sched_yield'}
LOCK = {'pthread_mutex_lock'}


def find_nm(given):
    if given:
        return given
    for cand in (shutil.which('llvm-nm'), '/opt/homebrew/opt/llvm/bin/llvm-nm', '/usr/local/opt/llvm/bin/llvm-nm',
                 *(f'/usr/lib/llvm-{v}/bin/llvm-nm' for v in range(30, 17, -1))):
        if cand and os.path.isfile(cand):
            return cand
    sys.exit('llvm-nm not found: pass --nm')


class Elf:
    """The text symbols of the unstripped link, sorted, and the two symbols that bound the eboot's code."""

    def __init__(self, path, nm):
        out = subprocess.run([nm, '-n', '--defined-only', '-C', path], capture_output=True, text=True, check=True).stdout
        self.addrs, self.names = [], []
        self.marks = {}
        for line in out.splitlines():
            parts = line.split(' ', 2)
            if len(parts) < 3:
                continue
            addr, kind, name = int(parts[0], 16), parts[1], parts[2]
            if name in ('__dso_handle', '__eh_frame_hdr_start'):
                self.marks[name] = addr
            if kind in 'tTwW' and not name.startswith('$'):
                self.addrs.append(addr)
                self.names.append(name)
        if '__dso_handle' not in self.marks:
            sys.exit('%s: no __dso_handle: not a PS5 title link' % path)
        self.base = self.marks['__dso_handle']
        self.code_size = max(self.marks.get('__eh_frame_hdr_start', 0) - self.base, 0)   # 0: the end is unknown

    def name(self, offset):
        """The symbol at or below the offset, inside the code; past its end (data, another image) the bare offset."""
        i = bisect.bisect_right(self.addrs, self.base + offset) - 1
        if i < 0 or (self.code_size and offset >= self.code_size):
            return 'eboot+0x%x' % offset
        return self.names[i]


def read_folded(path):
    head = {'images': {}, 'entries': [], 'hz': None}
    stacks = collections.Counter()
    with open(path, errors='replace') as f:
        for line in f:
            line = line.rstrip('\n')
            if line.startswith('#'):
                m = re.match(r'# image (\S+) 0x([0-9a-f]+) 0x([0-9a-f]+)', line)
                if m:
                    head['images'][m.group(1)] = (int(m.group(2), 16), int(m.group(3), 16))
                m = re.match(r'# entry (\S+) 0x([0-9a-f]+)', line)
                if m:
                    head['entries'].append((int(m.group(2), 16), m.group(1)))
                m = re.match(r'# sampling profiler, (\S+) Hz', line)
                if m:
                    head['hz'] = m.group(1)
                continue
            body, _, count = line.rpartition(' ')
            if not body or not count.isdigit():
                continue
            stacks[body] += int(count)
    head['entries'].sort()
    return head, stacks


class Namer:
    def __init__(self, elf, entries, window):
        self.elf, self.entries, self.window = elf, entries, window
        self.entry_addrs = [a for a, _ in entries]
        self.cache = {}

    def entry(self, addr):
        """(name, distance) of the nearest entry at or below addr, or (None, None)."""
        i = bisect.bisect_right(self.entry_addrs, addr) - 1
        if i < 0:
            return None, None
        return self.entries[i][1], addr - self.entries[i][0]

    def frame(self, f):
        """(display name, kind) for one frame: kind is 'eboot', a call's class ('wait', 'lock', 'syscall') or 'outside'."""
        hit = self.cache.get(f)
        if hit:
            return hit
        if '!+0x' in f:
            mod, off = f.split('!+0x', 1)
            res = (self.elf.name(int(off, 16)), 'eboot') if mod == 'eboot.bin' else (f, 'outside')
        elif f.startswith('0x'):
            addr = int(f, 16)
            name, dist = self.entry(addr)
            if name is not None and dist < self.window:
                kind = 'wait' if name in WAIT else 'lock' if name in LOCK else 'syscall'
                res = (name, kind)
            else:
                res = ('%s (%s+0x%x?)' % (f, name, dist) if name is not None and dist < 0x400 else f, 'outside')
        else:
            res = (f, 'eboot' if f != 'unknown' else 'outside')
        self.cache[f] = res
        return res


def short(name, width=100):
    return name if len(name) <= width else name[:width - 3] + '...'


def report(stacks, namer, top, thread_filter, label_filter):
    per_thread = collections.defaultdict(lambda: {
        'total': 0, 'split': collections.Counter(), 'flat': collections.Counter(), 'incl': collections.Counter(),
        'callers': collections.defaultdict(collections.Counter)})
    for body, n in stacks.items():
        parts = body.split(';')
        if len(parts) < 3:
            continue
        label, thread, frames = parts[0], parts[1], parts[2:]
        if thread_filter and thread not in thread_filter:
            continue
        if label_filter is not None and label != label_filter:
            continue
        marked = frames[-1] == '[wait]'
        if marked:
            frames = frames[:-1]
        if not frames:
            continue
        named = [namer.frame(f) for f in frames]   # outermost first
        t = per_thread[thread]
        t['total'] += n
        leaf, kind = named[-1]
        if kind in ('wait', 'lock', 'syscall'):
            split = '%s: %s' % (kind, leaf)
            flat = split
            above = [nm for nm, k in reversed(named[:-1]) if k == 'eboot'][:3]
            t['callers'][split][' <- '.join(short(a, 60) for a in above) or '(no eboot frame)'] += n
        elif kind == 'outside':
            split = '[wait] outside eboot' if marked else 'outside eboot'
            flat = 'outside eboot: %s' % leaf
        else:
            split = '[wait]' if marked else 'running in eboot'
            flat = leaf
        t['split'][split] += n
        t['flat'][flat] += n
        for name in set(nm for nm, _ in named):
            t['incl'][name] += n

    for thread, t in sorted(per_thread.items(), key=lambda kv: -kv[1]['total']):
        total = t['total']
        print('\n=== %s: %d samples' % (thread, total))
        waits = sum(v for k, v in t['split'].items() if k.startswith('wait:') or k.startswith('[wait]'))
        print('  waiting (blocking calls and [wait]): %d (%.1f %%)' % (waits, 100.0 * waits / total))
        print('\n  split')
        for k, v in t['split'].most_common():
            print('    %7d  %5.1f %%  %s' % (v, 100.0 * v / total, k))
        print('\n  leaf functions (flat)')
        for k, v in t['flat'].most_common(top):
            print('    %7d  %5.1f %%  %s' % (v, 100.0 * v / total, short(k)))
        if t['callers']:
            print('\n  who makes the calls (leaf <- eboot frames above it)')
            for call, callers in sorted(t['callers'].items(), key=lambda kv: -sum(kv[1].values())):
                print('    %s: %d' % (call, sum(callers.values())))
                for k, v in callers.most_common(5):
                    print('      %7d  %5.1f %%  %s' % (v, 100.0 * v / total, k))
        print('\n  inclusive (anywhere in the stack)')
        for k, v in t['incl'].most_common(top):
            print('    %7d  %5.1f %%  %s' % (v, 100.0 * v / total, short(k)))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('folded', help='the sampler output ([prof] sample_out, copied from the title folder)')
    ap.add_argument('--elf', required=True, help='the unstripped link output: toolchain-src/build/<name>/link/pie.elf')
    ap.add_argument('--nm', help='llvm-nm (default: from PATH or Homebrew LLVM)')
    ap.add_argument('--thread', action='append', help='only this thread (repeatable)')
    ap.add_argument('--label', help='only samples taken under this scene label')
    ap.add_argument('--top', type=int, default=30, help='rows per table (default 30)')
    ap.add_argument('--window', type=lambda v: int(v, 0), default=0x80,
                    help='bytes after a C library entry that still count as inside it (default 0x80)')
    args = ap.parse_args()

    head, stacks = read_folded(args.folded)
    elf = Elf(args.elf, find_nm(args.nm))
    print('%s: %d samples%s' % (args.folded, sum(stacks.values()), ', %s Hz' % head['hz'] if head['hz'] else ''))
    image = head['images'].get('eboot.bin')
    if image:
        size = image[1] - image[0]
        print('eboot.bin code at 0x%x-0x%x (%d bytes)' % (image[0], image[1], size))
        if elf.code_size and size != elf.code_size:
            print('WARNING: the ELF has %d bytes of code, the run had %d: not the eboot that ran, names are wrong' % (elf.code_size, size))
    else:
        print('WARNING: no "# image eboot.bin" line: eboot frames cannot be checked against the ELF')
    if not head['entries']:
        print('WARNING: no "# entry" lines: frames outside the eboot stay unnamed')
    report(stacks, Namer(elf, head['entries'], args.window), args.top, set(args.thread or ()), args.label)


if __name__ == '__main__':
    main()
