#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Generates the camera-pan stress run (Recompia test-tooling DSL, runtime/include/nxrt/tt_script.h) for the bench*-pan profiles of
# tools/ps5/deploy_game.py: the walk's start (tools/ps5/walk_script.py boot_lines) into the world, a run along walked places
# (tools/ps5/trace_route.py) to a point with a long view, then the camera turned with the right stick, slowly, a whole turn one way and
# a whole turn back, again and again, the player standing still. Players see frames dropped there: looking into the distance while the
# camera goes round the character.
# Each half turn starts with a mark in the log (`script: pan: N out|back (cold|warm)`): the first turn is cold (the view's textures,
# pipelines and streaming are new), the later ones warm. tools/ps5/bench_marks.py puts the benchmark's windows against the marks.
#
#   --trace       a trace.jsonl of a run that walked the area ([test] out), as for walk_script.py
#   --from        x y z: where the save puts the player
#   --at          x z: the point to stand on (the nearest walked place is used)
#   --tilt        frames the right stick is held up first (0.8), lifting the view from the player to the distance (default 20)
#   --stick       the right stick's deflection while turning (default 0.6, the slowest that turns: the game's camera ignores up
#                 to 0.5, and turns 0.97 rad/s at 0.6, 1.11 at 0.7, 1.30 at 0.8, 1.57 at 1; per second, whatever the frame rate)
#   --turn        frames one whole turn takes (default 389: 2 pi at 0.97 rad/s, at 60 fps)
#   --turns       how many turns out and back (each two whole turns, 13 s at the defaults; default 14, 3 minutes); past the last one
#                 the player stands still until the run ends
#
# usage: python3 -I tools/ps5/pan_script.py <out.nxs> --trace T --from X Y Z --at X Z [--tilt N] [--stick S] [--turn N] [--turns N]
import argparse, sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import trace_route  # noqa: E402
from walk_script import boot_lines  # noqa: E402


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('out')
    ap.add_argument('--trace', required=True)
    ap.add_argument('--from', dest='start', nargs=3, type=float, required=True)
    ap.add_argument('--at', nargs=2, type=float, required=True)
    ap.add_argument('--tilt', type=int, default=20)
    ap.add_argument('--stick', type=float, default=0.6)
    ap.add_argument('--turn', type=int, default=389)
    ap.add_argument('--turns', type=int, default=14)
    a = ap.parse_args()
    if not 0.5 < a.stick <= 1 or a.turn < 1 or a.turns < 1 or a.tilt < 0:
        sys.exit('pan_script: --stick is in (0.5, 1], --turn and --turns at least 1, --tilt at least 0')
    adj, centre = trace_route.load(a.trace)
    sx, sy, sz = a.start
    here = trace_route.nearest(centre, sx, sz)
    there = trace_route.nearest(centre, *a.at)
    path = trace_route.route(adj, here, there) if here != there else [here]
    if not path:
        sys.exit('pan_script: no walked route from --from to --at')
    L = boot_lines(sy, 'pan')
    if len(path) > 1:
        L += ['@log pan: to the view point', 'hold B'] + trace_route.goto_lines(centre, path) + ['release B']
    # the run's last steps leave the player turning: stand, let the walk's camera settle behind it
    L += ['@sleep 3000', '@log pan: at %.0f %.0f' % centre[there]]
    if a.tilt:
        L.append('stick right 0 0.8 for %d' % a.tilt)
    L.append('@shot view')
    for n in range(1, a.turns + 1):
        kind = 'cold' if n == 1 else 'warm'
        L += ['@log pan: %d out (%s)' % (n, kind), 'stick right %.2f 0 for %d' % (a.stick, a.turn),
              '@log pan: %d back (%s)' % (n, kind), 'stick right %.2f 0 for %d' % (-a.stick, a.turn)]
    # A script that reaches its end ends the run (exit code 0): stand still instead, until the run's own end timer.
    L += ['@log pan: done, standing still until the run ends', '@timeout 0', '@frame 4000000000']
    Path(a.out).write_text('\n'.join(L) + '\n')
    print('pan_script: %d lines, %d walked places to the view point at %.0f %.0f' % (len(L), len(path), *centre[there]))


if __name__ == '__main__':
    main()
