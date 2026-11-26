#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Generates an unattended walk (Recompia test-tooling DSL, runtime/include/nxrt/tt_script.h) for a run with nobody at the controller,
# such as game-build/ps5/pkp-walk.ini: A through the title and the load, then rounds of runs over places a previous run's trace walked
# (tools/ps5/trace_route.py's graph), so the walk stays where the player can go and does not drop back into the start area. Each round
# runs (B held) along a route to a random walked place, pans the camera and sometimes presses A (interact), X (the bag) or B, each
# followed by B to leave what it opened. A is also pressed every sixth point of a route: a dialog the game opens on its own (Tangrowth
# calls the player back from the edge of the area) stops the walk until A closes it. A @goto that is not reached in 150 frames (5 s at
# 30 fps) is logged and skipped. Deterministic (seeded).
#
#   --trace     a trace.jsonl of a run that walked the area ([test] out)
#   --from      x y z: where the save puts the player (a probe run's first `pos`, read from the save before the world runs)
#   --area      xmin xmax zmin zmax: the walked places the rounds go to and through; the route from --from to the area may cross others.
#               Keep it inside the trace's own extent: the places at its edge are where the game turned the player back
#   --rounds    how many rounds (each a route, about 10-40 s, 22 s on average on the Mac): more than the run needs, as the run's own end
#               timer stops it; past the last one the player stands still
#
# usage: python3 -I tools/ps5/walk_script.py <out.nxs> --trace T --from X Y Z --area XMIN XMAX ZMIN ZMAX [--rounds N] [--seed N]
import argparse, collections, random, sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import trace_route  # noqa: E402


def largest_component(adj, cells):
    """The largest set of cells that can all reach each other along walked steps: a walk among them never strands itself."""
    back = collections.defaultdict(set)
    for u, vs in list(adj.items()):
        for v in vs:
            back[v].add(u)

    def reach(graph, s):
        seen = {s}
        q = collections.deque([s])
        while q:
            for v in graph[q.popleft()]:
                if v not in seen:
                    seen.add(v)
                    q.append(v)
        return seen
    best, done = set(), set()
    for c in sorted(cells):
        if c not in done:
            comp = reach(adj, c) & reach(back, c)
            done |= comp
            if len(comp) > len(best):
                best = comp
    return best


def boot_lines(sy, tag='walk'):
    """From the title into the world of the save whose player stands at height sy; the log marks start with tag. A every 60 frames (2 s at 30 fps) until the game has
    a player: it has none on the title, and makes one, at the position the save holds, as the save starts loading. Then B every 2 s
    until the player stands lower than that: the world runs and drops it onto the ground (the save keeps it a little above). No
    timeouts: a run stuck there idles until its end timer, rather than ending early. The save's play time is no signal: it only
    changes when the game saves."""
    return ['@log %s: boot' % tag,
            '@mashuntil A every 60 until state >= 0 timeout=0',
            '@log %s: loading' % tag,
            '@mashuntil B every 60 until py < %.2f timeout=0' % (sy - 0.5),
            # the world runs a few seconds before the loading screen goes
            '@log %s: in the world' % tag, '@sleep 8000', 'press B', '@sleep 1000', '@shot loaded']


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('out')
    ap.add_argument('--trace', required=True)
    ap.add_argument('--from', dest='start', nargs=3, type=float, required=True)
    ap.add_argument('--area', nargs=4, type=float, required=True)
    ap.add_argument('--rounds', type=int, default=300)
    ap.add_argument('--seed', type=lambda v: int(v, 0), default=0x5EED)
    a = ap.parse_args()
    rnd = random.Random(a.seed)
    x0, x1, z0, z1 = a.area
    inside = lambda f, x, z: x0 <= x <= x1 and z0 <= z <= z1
    adj_all, centre_all = trace_route.load(a.trace)
    adj, centre = trace_route.load(a.trace, inside)

    sx, sy, sz = a.start
    L = boot_lines(sy)
    places = sorted(largest_component(adj, centre))
    if len(places) < 10:
        sys.exit('walk_script: only %d walked places in the area are reachable both ways' % len(places))
    here = trace_route.nearest(centre_all, sx, sz)
    entry = trace_route.nearest({c: centre[c] for c in places}, sx, sz)
    if here != entry:
        path = trace_route.route(adj_all, here, entry)
        if not path:
            sys.exit('walk_script: no walked route from --from into the area')
        L += ['@log walk: into the area', 'hold B'] + trace_route.goto_lines(centre_all, path) + ['release B']
    here = entry
    for it in range(a.rounds):
        to = rnd.choice(places)
        path = trace_route.route(adj, here, to) if to != here else None
        if not path:
            continue
        steps = trace_route.goto_lines(centre, path, timeout=150)
        for i in range(len(steps) - 1, 0, -1):
            if i % 6 == 0: steps.insert(i, 'press A')
        L += ['@log walk: round %d' % it, 'hold B'] + steps + ['release B']
        L.append('stick right %.2f 0 for %d' % (rnd.choice([-1, 1]), rnd.randint(30, 90)))
        r = rnd.random()
        if r < 0.25: L += ['press A', '@sleep 1500', 'press B', '@sleep 800', 'press B']
        elif r < 0.35: L += ['press X', '@sleep 1500', 'press B']
        elif r < 0.45: L.append('press B')
        here = to
    # A script that reaches its end ends the run (exit code 0): the walk stands still there instead, until the run's own end timer.
    L += ['@log walk: script done, standing still until the run ends', '@timeout 0', '@frame 4000000000']
    Path(a.out).write_text('\n'.join(L) + '\n')
    print('walk_script: %d lines, %d places in the area' % (len(L), len(places)))


if __name__ == '__main__':
    main()
