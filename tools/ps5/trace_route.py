#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Route between two points over the cells a previous run's trace walked (directed: a drop is one-way). Prints @goto lines for the
# test tooling (with [test] goto_mirror = 1 for this game). tools/ps5/walk_script.py plans its walk with the same graph.
# usage: python3 -I tools/ps5/trace_route.py <trace.jsonl> <from x> <from z> <to x> <to z>
import collections, json, sys

CELL = 60.0   # world units


def cell(x, z):
    return int(x // CELL), int(z // CELL)


def load(trace, keep=lambda f, x, z: True):
    """The walked graph of a trace: (adj, centre). adj[c] = the cells walked to from c in one step; centre[c] = the first point seen
    there. keep(frame, x, z) leaves points out (a step across a left-out point is no edge)."""
    adj = collections.defaultdict(set)
    centre = {}
    prev = None
    for line in open(trace):
        try:
            d = json.loads(line)
        except ValueError:
            continue
        p = d.get('pos')
        if not p or 'f' not in d:
            continue
        if not keep(d['f'], p[0], p[2]):
            prev = None
            continue
        c = cell(p[0], p[2])
        centre.setdefault(c, (p[0], p[2]))
        if prev and prev != c and abs(prev[0] - c[0]) <= 2 and abs(prev[1] - c[1]) <= 2:
            adj[prev].add(c)
        prev = c
    return adj, centre


def nearest(centre, x, z):
    return min(centre, key=lambda c: (centre[c][0] - x) ** 2 + (centre[c][1] - z) ** 2)


def route(adj, s, t):
    """The cells from s to t along walked steps (breadth first), or None."""
    par = {s: None}
    q = collections.deque([s])
    while q:
        u = q.popleft()
        if u == t:
            break
        for v in adj[u]:
            if v not in par:
                par[v] = u
                q.append(v)
    if t not in par:
        return None
    path = []
    u = t
    while u is not None:
        path.append(u)
        u = par[u]
    return path[::-1]


def goto_lines(centre, path, radius=45, timeout=300):
    """Every second cell of the path, and its last: one @goto each (soft, so a missed point is logged and the walk goes on)."""
    return ['@goto %.0f %.0f %d soft timeout=%d' % (*centre[c], radius, timeout) for c in path[1::2] + [path[-1]]]


def main():
    trace, sx, sz, tx, tz = sys.argv[1], *map(float, sys.argv[2:6])
    adj, centre = load(trace)
    path = route(adj, nearest(centre, sx, sz), nearest(centre, tx, tz))
    if not path:
        sys.exit('no route')
    print('\n'.join(goto_lines(centre, path)))


if __name__ == '__main__':
    main()
