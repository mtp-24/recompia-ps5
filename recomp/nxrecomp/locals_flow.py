# SPDX-License-Identifier: GPL-3.0-or-later
"""The control flow and data flow of one function's statements for the locals rewrite (locals.py): the statement graph,
the registers that may differ from the Ctx (dirty), the locals valid after a statement, loops and liveness."""
from .locals_text import GOTO, LABEL_DISPATCH, TERMINAL


def cfg(stmts, pads):
    """(texts, index, succ, falls, roots) of a function's statements: gotos and fall-throughs (falls[i]: statement i can
    fall into i + 1). An unresolved br (`goto L_dispatch`) may go to any statement."""
    texts = [t for _, t in stmts]
    n = len(texts)
    index = {pc: i for i, (pc, _) in enumerate(stmts) if pc is not None}
    succ, falls = [], []
    for i, t in enumerate(texts):
        s = [index[int(m.group(1), 16)] for m in GOTO.finditer(t) if int(m.group(1), 16) in index]
        if 'goto ' + LABEL_DISPATCH in t:
            s = list(range(n))
        f = i + 1 < n and not TERMINAL.match(t.strip())
        if f:
            s.append(i + 1)
        succ.append(s)
        falls.append(f)
    roots = [0] + [index[p] for p in pads if p in index]
    return texts, index, succ, falls, roots


def dirty_flow(n, roots, succ, writes, info, force):
    """Registers that may differ from the Ctx on entry to each statement (may: union over predecessors); force[i]: stored
    at the start of statement i. Not reached in the flow: none."""
    dirty = [None] * n
    work = []
    for r in roots:
        if dirty[r] is None:
            dirty[r] = set()
            work.append(r)
    while work:
        i = work.pop()
        out = dirty_out(i, dirty, writes, info, force)
        for s in succ[i]:
            if dirty[s] is None or not out <= dirty[s]:
                dirty[s] = (dirty[s] or set()) | out
                work.append(s)
    return [d if d is not None else set() for d in dirty]


def dirty_out(i, dirty, writes, info, force):
    """Registers that may differ from the Ctx after statement i."""
    if info[i] is not None:
        return set(info[i][1])
    return ((dirty[i] or set()) - force[i]) | writes[i]


def cycles(succ):
    """Per statement, the number of the strongly connected component of the flow it is in, or -1 - i for statement i
    when it is in no cycle (Tarjan, iterative): two statements are in one loop exactly when the numbers are equal."""
    n = len(succ)
    index, low, on, stack, comp = [None] * n, [0] * n, [False] * n, [], [None] * n
    counter, ncomp = 0, 0
    for root in range(n):
        if index[root] is not None:
            continue
        work = [(root, 0)]
        while work:
            v, k = work.pop()
            if k == 0:
                index[v] = low[v] = counter
                counter += 1
                stack.append(v)
                on[v] = True
            if k < len(succ[v]):
                work.append((v, k + 1))
                w = succ[v][k]
                if index[w] is None:
                    work.append((w, 0))
                elif on[w]:
                    low[v] = min(low[v], index[w])
                continue
            if low[v] == index[v]:
                members = []
                while True:
                    w = stack.pop()
                    on[w] = False
                    members.append(w)
                    if w == v:
                        break
                cyclic = len(members) > 1 or v in succ[v]
                for w in members:
                    comp[w] = ncomp if cyclic else -1 - w
                ncomp += 1
            if work:
                u = work[-1][0]
                low[u] = min(low[u], low[v])
    return comp


def vout(j, valid, loads, writes, info, eager, allr):
    """Registers whose local is valid after statement j."""
    after = info[j]
    if after is None:
        return valid[j] | loads[j] | writes[j]
    kind, wr = after
    return (allr if kind == 'all' else eager) | wr


def live_after(succ, reads, writes, spills):
    """Per statement, the registers that may be read (or stored by a spill: spills[i]) after it before being written."""
    n = len(succ)
    preds = [[] for _ in range(n)]
    for i, s in enumerate(succ):
        for j in s:
            preds[j].append(i)
    live_in = [set() for _ in range(n)]
    work = list(range(n))
    while work:
        i = work.pop()
        lo = set().union(*[live_in[s] for s in succ[i]])
        li = reads[i] | spills[i] | (lo - writes[i])
        if li != live_in[i]:
            live_in[i] = li
            work.extend(preds[i])
    return [set().union(*[live_in[s] for s in succ[i]]) for i in range(n)]
