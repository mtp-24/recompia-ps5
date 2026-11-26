# SPDX-License-Identifier: GPL-3.0-or-later
"""'lean' (locals.py): which flag syncs at calls, returns and tail exits the whole module can look at."""
import functools
import re

from .locals_flow import cfg
from .locals_text import (CALL_C, DIRECT, FLAG_CALL, FLAG_DEF_NAMES, FLAG_RAW, FLAT_RUNTIME, GOTO, LABEL_DISPATCH, MEMO,
                          MIDHOOK, NO_CTX_ESCAPE, SAFE, TAILCALL_NAMES, call_args, calls_out, close_paren,
                          conditional_escape, escapes, flag_effect)

# Flags across calls, from a summary of the whole module.
#
# 'exact' stores F into the Ctx in front of every lifted call and at every return and loads it after every call, because
# the callee may read the flags it is entered with and the caller may read the flags the callee leaves. Compiled code
# almost never does either, but the lifter makes it happen (a function split at a branch target or a hook site is
# entered with live flags). flag_flow() follows, inside one function, where the flags present at its entry and the flags
# each call leaves can be looked at before a definition replaces them ("observed"), and by what:
#   'R'    a flag read
#   g      a call of / tail exit to the lifted function g of this module: observed if g reads its entry flags (NEEDS_IN g)
#   'X'    a call or tail exit into code reached from outside the direct calls (call_indirect, an import, a runtime call
#          that runs guest code): observed if such code may read its entry flags (FlagTable.ind_in, below)
#   'out'  a return or a tail exit (the target may leave them as they are): observed if a caller reads this function's
#          flags after calling it (NEEDS_OUT self)
# A runtime call that runs no guest code and leaves NZCV alone (FLAT_RUNTIME) observes nothing and changes nothing: the
# rewrite stores F in front of it where a definition reaches and loads it back after, so F keeps its value and sources.
# summarize() keeps that per function; solve() runs over every function of the module (the driver's summary pass, before
# any function is rewritten) to the least fixpoint of
#   NEEDS_IN(f)   the entry flags of f are observed in f
#   NEEDS_OUT(g)  f calls g and the flags g leaves are observed in f; f tail-exits (or falls) to g and NEEDS_OUT(f);
#                 g's caller is outside the lifted code (the module's entry point: the host reads the flags it leaves)
# Passing through a callee. The flags in front of a direct call of g are still there after it unless g defines them, so
# flag_flow() tags each value with the set of direct callees it went through (its "via") and an observation of it holds
# only if no callee in its via KILLS. KILLS(g) is the greatest fixpoint of: every way from g's entry (or a landing pad)
# to a return or a tail exit defines the flags, or goes through a call of / tail exit to a function that KILLS (via of
# the E/P 'out' observations, summarize()). Taken as not KILLS: a function of another module, an import, anything(). A
# call of a KILLS function is a definition (what it leaves is its own); one that does not KILLS passes the caller's
# flags on. Vias are kept small (_norm): a smaller via is a weaker condition, so dropping callees from one only adds
# observations.
# plan() then stores F in front of a call of g only if NEEDS_IN(g), or if what the call leaves is observed and g does not
# KILLS (the flags may come back through g); loads it after the call only if what the call leaves is observed; stores it at a return
# only if NEEDS_OUT(self) and at a tail exit to g only if NEEDS_IN(g) or NEEDS_OUT(self) and g does not KILLS. An indirect
# tail exit and the runtime calls keep the 'exact' syncs. A mid-function hook's early return leaves the function, so a
# definition after it in its statement is on every path that goes on (_flag_events). A function the rewrite leaves as
# it is (unresolved br, optnone) gets its summary from its own text all the same (the eager code keeps the flags in the
# Ctx: the same flow); one whose text flag_flow cannot follow (an escape under control flow) gets anything(): it reads
# its entry flags and what everything it calls leaves.
#
# Where an unresolved br goes inside its function. Any statement, unless no table arithmetic can reach its target
# register (jumptables.bound_dispatch: a data flow over the function's instructions); then only the statements whose
# address the program holds as a value: in its data or relocations (driver.held_code), as a literal of the lifted code
# (adr, adrp + add, a return address) or in a 4 KiB page an adrp literal names (held_targets, check_held). Taken as
# true: code addresses come only from those and from table arithmetic (the same as for "entered", below), and a target
# computed by table arithmetic is jumped to by a br of the function that computed it. A jump table read without a
# bound is cut to the run of entries before the next address the code names with adrp (jumptables.lean_tables; the
# assumptions are named there); the lift's switch lists only those targets.
#
# Code reached from outside the direct calls: the module's entry point, its exported symbols, the game config's extra
# entries, and every function whose address the module's code or data may hold ("entered", from the driver). Whoever
# enters one that way (call_indirect, an import's caller in another module, the runtime calling back from inside an
# import) may read the flags it leaves, and no module's lift sees another's table, so every entered function has
# NEEDS_OUT, and the exported ones and the entry point are external as well. An import is a runtime call: the flags are
# stored in front of it and loaded after it as in 'exact'. Their entry flags: solve() first takes ind_in = False and
# checks it: no entered function may have NEEDS_IN; if one does, ind_in = True (F is stored in front of every
# call_indirect) and the fixpoint is taken again (the lift log names them).
#
# The rewrite needs the same flow the summary pass followed (the same statements): summarize() keeps the part plan()
# uses, and the driver keeps it on disk between the passes.

class FlagTable(dict):
    """{entry: (NEEDS_IN, NEEDS_OUT, KILLS)} of a module ('lean'), and ind_in: code entered from outside the direct calls
    may read its entry flags; ind_out: every function entered that way stores its flags at returns (always, solve()).
    A function not in the table (another module's) is taken as reading them, and as not KILLS."""
    ind_in = ind_out = True

    def nin(self, g):
        return self.get(g, (True, True, False))[0]

    def nout(self, g):
        return self.get(g, (True, True, False))[1]

    def kills(self, g):
        return self.get(g, (True, True, False))[2]


class LeanStmt:
    """The 'lean' syncs of one statement: calls / icalls [(store F in front, load F after)] per call of a lifted
    function of this module / per call_indirect, in text order; ret: store F at a return; table: the FlagTable (a tail
    exit to g stores F if NEEDS_IN(g), or if ret and g may leave the flags it was entered with)."""
    def __init__(self, ret, table):
        self.calls, self.icalls, self.ret, self.table = [], [], ret, table


def holds(conds, nin, out, ind_in, kills=lambda g: False):
    """Whether one of the observations in conds happens (see above): conds holds (what, via) pairs; via: the direct
    callees the flags passed through on the way, any of which KILLS means they cannot get there."""
    for c, via in conds:
        if via and any(kills(g) for g in via):
            continue
        if c == 'R' or (c == 'out' and out) or (c == 'X' and ind_in) or (c not in ('out', 'X') and nin(c)):
            return True
    return False


VIA_MAX = 8     # callees remembered per way through calls (fewer conditions: the flags are taken to get through more)


def _norm(items):
    """The (source, via) pairs of a state, reduced: per source only the smallest vias (a larger one gets through only
    where a smaller one does), at most VIA_MAX of them (else their intersection: it gets through wherever one does).
    The result does not depend on the order of items."""
    # A state whose sources are each there once is already what this returns, and the small states (a handful of pairs,
    # the common ones) usually are; this runs at every join of the flow, so the check comes first. A large state (a
    # function with hundreds of calls before it) mostly is not, and takes the slow path below.
    out = frozenset(items)
    seen = set()
    for b, _ in out:
        if b in seen:
            break
        seen.add(b)
    else:
        return out
    by = {}
    for b, v in out:
        by.setdefault(b, set()).add(v)
    pairs = []
    for b, vs in by.items():
        if len(vs) > 1:
            if frozenset() in vs:
                vs = [frozenset()]
            else:
                keep = []
                for v in sorted(vs, key=len):
                    if not any(u <= v for u in keep):
                        keep.append(v)
                vs = [frozenset.intersection(*keep)] if len(keep) > VIA_MAX else keep
        pairs.extend((b, v) for v in vs)
    return frozenset(pairs)


@functools.lru_cache(maxsize=MEMO)
def _flag_events(t):
    """[(pos, order, kind, arg)] of one statement's original text in text order: flag reads and definitions (arg: the
    definition is on every path), calls ('call' g, 'icall' call_indirect, 'ind' a runtime call that may run guest code,
    'flat' one that does not), tail exits ('tail' g or None), returns, gotos and the jump of an unresolved br."""
    ev = []
    for m in FLAG_RAW.finditer(t):
        ev.append((m.start(), 0, 'read', None))
    # A mid-function hook's early return leaves the function (its 'ret' event comes first): the rest of the statement runs
    # on the one path that goes on, so a definition there is on every path that reaches what follows.
    always = flag_effect(MIDHOOK.sub('nx_site_midhook(c, 0);', t) if 'nx_site_midhook' in t else t)[2]
    for m in FLAG_CALL.finditer(t):
        name = m.group(1)
        if name in ('cond', 'get_nzcv'):
            ev.append((m.start(), 0, 'read', None))
            continue
        if name in ('adds64', 'adds32'):
            args, _ = call_args(t, m.end() - 2)
            if (args[3] if len(args) == 4 else '') not in ('0', '1'):
                ev.append((m.start(), 0, 'read', None))      # ADCS / SBCS: carry in
        ev.append((close_paren(t, m.end() - 2), 1, 'def', always))
    consumed = set()
    for pos in calls_out(t):
        m = NO_CTX_ESCAPE.match(t, pos)
        name = m.group(1) if m else CALL_C.match(t, pos).group(1).split('::')[-1]
        end = close_paren(t, t.index('(', pos))
        tail = re.match(r'\s*;\s*return;', t[end:])
        d = DIRECT.match(name)
        if tail and TAILCALL_NAMES.match(name):
            consumed.add(end + tail.end() - len('return;'))
            ev.append((pos, 2, 'tail', int(d.group(1), 16) if d else None))
        elif d:
            ev.append((pos, 2, 'call', int(d.group(1), 16)))
        elif TAILCALL_NAMES.match(name):
            ev.append((pos, 2, 'icall', None))
        elif name in FLAT_RUNTIME:
            ev.append((pos, 2, 'flat', None))
        else:
            ev.append((pos, 2, 'ind', None))
    for m in re.finditer(r'\breturn;', t):
        if m.start() not in consumed:
            ev.append((m.start(), 2, 'ret', None))
    for m in GOTO.finditer(t):
        ev.append((m.start(), 2, 'goto', int(m.group(1), 16)))
    for m in re.finditer(r'goto ' + LABEL_DISPATCH + ';', t):
        ev.append((m.start(), 2, 'dispatch', None))
    ev.sort(key=lambda e: (e[0], e[1]))
    return tuple(ev)


def flag_flow(texts, succ, roots, falls, index, dispatch=None):
    """-> (obs, sites, isites, tails, itail). Sources of the value in F: 'E' the entry flags, 'P' a landing pad's,
    ('c', i, j) what the j-th direct call of statement i leaves, ('i', i, j) what its j-th call_indirect leaves, 'I' what
    a runtime call that may run guest code leaves. The state is a set of (source, via): via is the set of direct callees
    the value went through (each may leave the flags it was entered with, unless it KILLS). obs: source -> {(what, via)}:
    the observations that can see it before a definition replaces it (a definition under control flow replaces
    nothing). sites: [(i, j, g)] every direct non-tail call; isites: [(i, j)] every non-tail call_indirect; tails: the
    direct tail exit targets; itail: an indirect tail exit. dispatch: the statements an unresolved br may go to (None:
    any)."""
    n = len(texts)
    evs = [_flag_events(t) for t in texts]
    state = [None] * n
    obs = {}
    work = []
    none = frozenset()

    queued = [False] * n

    def push(i):
        if not queued[i]:
            queued[i] = True
            work.append(i)

    def join(i, s):
        if state[i] is None:
            state[i] = s
            push(i)
        elif not s <= state[i]:
            new = _norm(state[i] | s)
            if new != state[i]:
                state[i] = new
                push(i)

    def see(s, what, extra=None):
        for src, via in s:
            if extra is not None and len(via) < VIA_MAX:
                via = via | {extra}
            obs.setdefault(src, set()).add((what, via))
    join(roots[0], frozenset([('E', none)]))
    for r in roots[1:]:
        join(r, frozenset([('P', none)]))
    disp = none                                    # what an unresolved br brings to every statement it may go to
    while work:
        i = work.pop()
        queued[i] = False
        s, j, k = state[i], 0, 0
        if disp and (dispatch is None or i in dispatch):
            s = _norm(s | disp) if s is not None else disp
        if s is None:
            continue
        for _, _, kind, arg in evs[i]:
            if kind == 'read':
                see(s, 'R')
            elif kind == 'def':
                if arg:
                    s = none
            elif kind == 'call':                   # the callee may leave the flags it was entered with
                see(s, arg)
                s = _norm([(b, v | {arg} if len(v) < VIA_MAX else v) for b, v in s] + [(('c', i, j), none)])
                j += 1
            elif kind == 'icall':
                see(s, 'X')
                s, k = s | {(('i', i, k), none)}, k + 1
            elif kind == 'ind':
                see(s, 'X')
                s = s | {('I', none)}
            elif kind == 'tail':                   # the target may leave them for this function's caller
                see(s, 'X' if arg is None else arg)
                see(s, 'out', arg)
            elif kind == 'ret':
                see(s, 'out')
            elif kind == 'goto':
                if arg in index:
                    join(index[arg], s)
            elif kind == 'dispatch':               # a statement it may go to, or call_indirect and leave
                see(s, 'X')
                see(s, 'out')
                if not s <= disp:
                    disp = _norm(disp | s)
                    for x in (range(n) if dispatch is None else dispatch):
                        if x != i:
                            push(x)
        if falls[i]:
            join(i + 1, s)
    sites, isites, tails, itail = [], [], [], False
    for i, ev in enumerate(evs):
        j = k = 0
        for _, _, kind, arg in ev:
            if kind == 'call':
                sites.append((i, j, arg))
                j += 1
            elif kind == 'icall':
                isites.append((i, k))
                k += 1
            elif kind == 'tail':
                if arg is None:
                    itail = True
                else:
                    tails.append(arg)
            elif kind == 'dispatch':
                itail = True
    return dict((src, _norm_obs(o)) for src, o in obs.items()), sites, isites, tails, itail


def _norm_obs(o):
    """(what, via) pairs reduced as _norm does, per what"""
    return frozenset((w, v) for (w, v) in _norm(((w, v) for w, v in o)))


LITERAL = re.compile(r'\b0x([0-9a-f]{6,16})ULL\b')
# Not an address the code holds: the pc a function records (c->fn) and the site address a hook call passes (the hooks
# look it up; a hook runs guest code only on a saved and restored Ctx, see FLAT_RUNTIME).
SITE_ARG = re.compile(r'(?:\bc->fn = |\b(?:%s)\(c, )0x[0-9a-f]+ULL' % '|'.join(sorted(FLAT_RUNTIME)))


def summarize(stmts, pads=(), reach=None, keep=None, entry=None):
    """The flag summary of one function from its statements before the rewrite: (entry observations, ((g, observations
    of what that call leaves) per direct call), direct tail exit targets, observations of what code entered from outside
    the direct calls leaves, indirect tail exit, the address literals in its text (FlagTable taken), the vias by which
    the entry or a landing pad's flags reach an exit (KILLS)). reach: None, or the addresses an unresolved br of this
    function may go to inside it (held_targets()); None: any statement. keep: a dict that gets keep[entry] = what
    plan() needs of the flow (the observations of what each call leaves, the call sites)."""
    texts, index, succ, falls, roots = cfg(stmts, pads)
    lits = frozenset(int(m.group(1), 16) for t in texts for m in LITERAL.finditer(SITE_ARG.sub('', t)))
    if any(escapes(t) and conditional_escape(t) for t in texts):
        return anything(texts, lits)
    dispatch = None if reach is None else frozenset(index[pc] for pc in reach if pc in index)
    obs, sites, isites, tails, itail = flag_flow(texts, succ, roots, falls, index, dispatch)
    if keep is not None:
        keep[entry] = (dict((k, v) for k, v in obs.items() if isinstance(k, tuple)), sites, isites)
    outside = set(obs.get('I', ())) | set(obs.get('P', ()))
    for i, k in isites:
        outside |= obs.get(('i', i, k), set())
    through = frozenset(v for src in ('E', 'P') for w, v in obs.get(src, ()) if w == 'out')
    return (obs.get('E', frozenset()), tuple((g, obs.get(('c', i, j), frozenset())) for i, j, g in sites),
            tuple(sorted(set(tails))), _norm_obs(outside), itail, lits, through)


HELD = 'held'


def held_targets(stmts, held):
    """The statements of a function an unresolved br may go to when its target takes no table arithmetic: only an
    address the program holds as a value can be one. held: the module's data words and relocation addends; with them
    the literals of the function's own text and every address in a 4 KiB page an adrp literal of it names (the other
    functions' literals: check_held())."""
    texts = [t for _, t in stmts]
    lits = {int(m.group(1), 16) for t in texts for m in LITERAL.finditer(SITE_ARG.sub('', t))}
    pages = {a for a in lits if a % 4096 == 0}
    return frozenset(pc for pc, _ in stmts if pc is not None and (pc in held or pc in lits or pc - pc % 4096 in pages))


def check_held(sums):
    """Takes the summaries[HELD, entry] notes out of sums (apply()) and puts back the summary without the dispatch limit
    for each function where another function's literal (or a 4 KiB page an adrp literal names) is one of the addresses
    the limit left out. -> the entries kept limited."""
    notes = {k[1]: sums.pop(k) for k in [k for k in sums if isinstance(k, tuple) and k[0] == HELD]}
    lits = set()
    for s in sums.values():
        if s != IMPORT:
            lits |= s[5]
    pages = {a for a in lits if a % 4096 == 0}
    kept = []
    for f, (others, whole) in sorted(notes.items()):
        if any(pc in lits or pc - pc % 4096 in pages for pc in others):
            sums[f] = whole
        else:
            kept.append(f)
    return kept


def anything(texts, lits=frozenset()):
    """The summary of a function whose flag flow is not followed: it reads its entry flags and what everything it calls
    leaves (every lifted function it names gets NEEDS_OUT), may return its entry flags, and reads what code reached from
    outside leaves if it calls any."""
    named, other = set(), False
    for t in texts:
        for m in CALL_C.finditer(t):
            name = m.group(1).split('::')[-1]
            d = DIRECT.match(name)
            if d:
                named.add(int(d.group(1), 16))
            elif not (name in SAFE or name in FLAT_RUNTIME or name in FLAG_DEF_NAMES or name in ('cond', 'get_nzcv')):
                other = True
    none = frozenset()
    R = frozenset([('R', none)])
    return (R | {('out', none)}, tuple((g, R) for g in sorted(named)), (), R if other else frozenset(), other, lits,
            frozenset([none]))


STUB = re.compile(r'^void f_[0-9a-f]+\(Ctx \*__restrict c\) \{ (?:f_([0-9a-f]+)\(c\)|(host_import)\(c, [^;]*\)); \}$')
IMPORT = 'import'
IMPORT_SUMMARY = (frozenset([('X', frozenset()), ('out', frozenset())]), (), (), frozenset(), False, frozenset(),
                  frozenset([frozenset()]))


def stub_summary(text):
    """The summary of a PLT stub: a tail call into this module, or IMPORT (a call into another module or the runtime:
    code entered from outside the direct calls); None for any other text."""
    m = STUB.match(text)
    if not m:
        return None
    if m.group(2):
        return IMPORT
    g = int(m.group(1), 16)
    return (frozenset([(g, frozenset()), ('out', frozenset([g]))]), (), (g,), frozenset(), False, frozenset(),
            frozenset([frozenset([g])]))


def _kills(sums):
    """KILLS(f): every way from f's entry (or a landing pad) to a return or tail exit defines the flags or goes through
    a callee that KILLS, so f never leaves the flags it was entered with. The greatest fixpoint: a way that goes through
    f itself again ends only through a way that does not."""
    kill = dict.fromkeys(sums, True)
    known = lambda g: kill.get(g, False)
    changed = True
    while changed:
        changed = False
        for f in sorted(sums):
            if kill[f] and any(not any(known(g) for g in via) for via in sums[f][6]):
                kill[f] = False
                changed = True
    return kill


def _fixpoint(sums, nout0, ind_in, kill):
    """NEEDS_IN, NEEDS_OUT: the least fixpoint (see above); nout0: the functions with NEEDS_OUT from the start."""
    nin = dict.fromkeys(sums, False)
    nout = {f: f in nout0 for f in sums}
    known_in = lambda g: nin.get(g, True)
    known_kill = lambda g: kill.get(g, False)
    order = sorted(sums)
    changed = True
    while changed:
        changed = False
        for f in order:
            entry, calls, tails = sums[f][:3]
            if not nin[f] and holds(entry, known_in, False, ind_in, known_kill):   # (at a return: the caller's flags)
                nin[f] = changed = True
            for g, cs in calls:
                if g in nout and not nout[g] and holds(cs, known_in, nout[f], ind_in, known_kill):
                    nout[g] = changed = True
            if nout[f]:
                for g in tails:
                    if g in nout and not nout[g]:
                        nout[g] = changed = True
    return nin, nout


def solve(sums, external=(), entered=()):
    """-> (FlagTable, report). sums: {entry: summarize() | IMPORT}; external: functions whose caller outside the lifted
    code reads their flags (NEEDS_OUT); entered: functions code outside the direct calls may enter: they get NEEDS_OUT
    (whoever enters them that way, in this module or another, may read what they leave) and are checked for NEEDS_IN
    (ind_in). report: (entered functions reading their entry flags (first pass), [(entry, what)] flags read that only a
    function this module does not lift can leave)."""
    imports = {f for f, s in sums.items() if s == IMPORT}
    sums = dict((f, IMPORT_SUMMARY if s == IMPORT else s) for f, s in sums.items())
    entered = set(entered) & set(sums)
    kill = _kills(sums)
    known_kill = lambda g: kill.get(g, False)
    ind_in = False
    nin, nout = _fixpoint(sums, set(external) | entered, ind_in, kill)
    bad_in = sorted(f for f in entered if nin[f] and f not in imports)
    if bad_in:                                     # code entered from outside reads its entry flags: publish for it
        ind_in = True
        nin, nout = _fixpoint(sums, set(external) | entered, ind_in, kill)
    known_in = lambda g: nin.get(g, True)
    foreign = []
    for f in sorted(sums):
        for g, cs in sums[f][1]:
            if g not in sums and holds(cs, known_in, nout[f], ind_in, known_kill):
                foreign.append((f, 'reads the flags of %x (not lifted here)' % g))
        if nout[f]:
            for g in sums[f][2]:
                if g not in sums:
                    foreign.append((f, 'tail exit to %x (not lifted here), and a caller reads its flags' % g))
    table = FlagTable((f, (nin[f], nout[f], kill[f])) for f in sorted(sums))
    table.ind_in = ind_in
    return table, (bad_in, foreign)
