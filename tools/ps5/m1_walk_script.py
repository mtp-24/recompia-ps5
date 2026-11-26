#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Generates the M1 walk script (Recompia test-tooling DSL, runtime/include/nxrt/tt_script.h): get past the title into the save,
# then <iterations> rounds (about 37 s each at 60 fps) of runs in pseudo-random directions with camera pans, interactions and digging. Deterministic (seeded).
import math, random, sys
# usage: python3 -I tools/ps5/m1_walk_script.py <out.nxs> [iterations]   ([test] script = <out.nxs>, frame_source = tick)
out, iters = sys.argv[1], int(sys.argv[2]) if len(sys.argv) > 2 else 70
rnd = random.Random(0x5EED)
# The title, its menu and the load take 40-90 s; A every 2 s for 100 s gets through them (an extra A in the world only interacts).
L = ['@log m1: boot', '@sleep 40000', '@shot title'] + ['press A', '@sleep 2000'] * 50 + ['@log m1: past the title', '@sleep 20000', '@shot loaded']
for it in range(iters):
    L.append('@log m1: iteration %d' % it)
    for seg in range(6):
        a = rnd.uniform(0, 2 * math.pi)
        run = rnd.random() < 0.7
        if run: L.append('hold B')
        L.append('stick left %.2f %.2f for %d' % (math.cos(a), math.sin(a), rnd.randint(180, 420)))
        if run: L.append('release B')
        L.append('stick right %.2f 0 for %d' % (rnd.choice([-1, 1]), rnd.randint(30, 90)))
        r = rnd.random()
        if r < 0.25: L.append('press A')
        elif r < 0.35: L.append('press X')
        elif r < 0.45: L.append('press B')
    if it % 5 == 4: L.append('@shot it%03d' % it)
L.append('@log m1: script done')
open(out, 'w').write('\n'.join(L) + '\n')
print(len(L), 'lines')
