# SPDX-License-Identifier: GPL-3.0-or-later
"""Guest registers and NZCV in C locals: a rewrite of one lifted function's statements (emit_function.lift_function).

The instruction lifters write every guest register and flag through the context (c->x[n], c->N ..., adds64(c, ...)), so
each guest instruction is a load and a store of Ctx memory, four stores per flag-setting instruction. The compiler removes
such a store only where it proves that nothing reads the Ctx before the next one, and it keeps no register in a host
register across a branch join. This pass moves them into locals that clang keeps in host registers and syncs with the Ctx
only where something else can see it. Modes (GameConfig.reg_locals, `nxrecomp lift --locals`): 'off' (this pass is not
run: the eager code), 'exact', 'aapcs' and 'lean' (below).

Registers. Every X register the function names (x0..x30, SP = x[31]) becomes a local `xN`. Before a statement part that
hands the Ctx to other code (a call of a lifted function, call_indirect, an SVC, MRS/MSR to the runtime, a site callout or
hook, a trap: escapes()) the registers that may differ from the Ctx are stored (spill), and a `return` spills first. Which
ones may differ is a forward data flow over the gotos and fall-throughs (dirty sets, may), followed in text order inside a
statement. After a lifted call the Ctx is the truth again: the callee, the runtime it reaches or an unwinder may have
changed any register. Locals are loaded lazily: a statement that reads a register whose local is not valid on every path
to it (valid sets, must) loads it from the Ctx first, which is current there because the register is dirty on no path. A
register dirty on one path and not valid on another (written in one branch only) is "eager": loaded at the entry and right
after every call, so it is always valid. After any other escape every local is loaded again (clang drops the loads nobody
reads). So wherever other code runs, the Ctx holds the registers the eager code would have stored there.

Flags. NZCV lives in a local `NxF F` (include/nxrecomp/locals.h): the packed N Z C V and the operands of the last
flag-setting add, subtract or logic instruction. Every definition writes both; a reader whose reaching definitions are
all of one kind (sub64, add32, logic64, ...) computes its condition from the operands, so `cmp x1, x2; b.lt` becomes
one signed compare; any other reader uses the packed form, and so does a reader that follows a reload of F inside its own
statement (a site hook in front of the instruction may have changed the Ctx's flags). clang drops what nobody reads, which
makes the flags lazy. F starts from the Ctx at the entry and is stored into the Ctx at tail exits (a branch to another
function, the fall into the next listed function, an indirect tail call) and at escapes to the runtime, which then reload
it; only where a definition can reach (F differs from the Ctx's flags otherwise). 'exact' also stores F before every
lifted call and at every return and loads it after the call, so the Ctx's NZCV is what the eager code leaves at every call
and return. 'aapcs' does neither: AAPCS64 neither passes NZCV to a callee nor returns it, so compiled code never reads
flags across a call or a return. A read that can see flags from before its function's entry or from a callee is counted
(Stats entry_reads, after_call; the lift log lists them with their addresses): such reads are where 'aapcs' differs from
'exact'. 'lean' gives the result of 'exact' with the syncs only where the whole module can look at them: it stores F in
front of a call only if the callee may read its entry flags or the caller reads the flags after it (the callee may leave
them as they were), loads it after a call only if the caller looks at the flags after it, and stores it at a return
only if a caller looks at them (the flag table: locals_lean.py). It also loads after a call only the eager
registers that are read before being written again.

Vector registers (GameConfig.vec_locals 'on' / 'check'). The vector registers v0..v31 the function names become locals
`vN` (NxV, locals.h: one host vector) in the same data flow: keys VB + n next to the X registers, dirty, valid, eager,
spilled and loaded where the X registers are, so the Ctx holds every vector register the eager code would have stored
there wherever other code runs, and after a lifted call it is their truth again (callee-saved d8..d15 are not trusted
either). One difference: a join where one is dirty on some paths and not loaded on others is resolved, where no path into
it comes from inside a loop, by storing it on the dirty edges instead of making it eager (plan()). What a statement reads
and writes of them comes from locals_vec.py, which also turns the helpers that index c->v themselves (v_tbl, v_ldn, v_stn)
into forms that take the registers, and writes the locals' lane accesses as NxV operations. A function whose text names a
vector register in a form locals_vec.py does not know (locals_vec.VOdd) keeps its vector registers in the Ctx, its X
registers and flags in locals (Stats.vleft). 'check' also compares, at every sync, each vector local taken to equal the
Ctx there (valid and not dirty) with it (nx_vcheck, locals.h): a test build. 'off' leaves the text exactly as it is.

What still sees a stale Ctx. Between two sync points the Ctx's x[] and NZCV are behind the locals. Code that runs there
without being called by the lifted function reads old values: another thread that looks at this thread's Ctx (the
runtime's freeze and crash reports print its lr / sp / fp and registers) and a host fault handler on one of the function's
own memory accesses. Both must treat the Ctx of a running thread as a hint. Everything the function calls, and every way
out of it (return, tail exit, an exception or longjmp out of a callee), finds the Ctx exact. The landing pads of a
function are entered through a new call of it (u_<entry>(c, pad)), so they start from the Ctx like the entry does.

Left as they were (apply() returns None and Stats.left counts the reason): functions with an unresolved `br` (their
dispatch can enter any instruction), functions compiled with optnone (no SROA, the locals would only add stack traffic),
any function whose text uses c->x with a computed index or takes a register's address, any with a register write under
control flow other than a mid-function hook's `if (...) return;`, any with an escape that is not a tail exit under
control flow (its sync would run on one path only), and any that reads a register after a lifted call inside one statement
(only the eager registers are loaded there). The lifter emits none of the last two today; they guard the pass against a
new statement form.

Design after valentderah/totk-pc-recomp recomp/regs.py and recomp/flags.py (MIT License, Copyright (c) 2026 Valiantsin
Dzerakh; see recomp/THIRD_PARTY.md): dirty-set spills, conditions from the operands of the reaching definition kind,
AAPCS64 flags. Re-implemented for this lifter's statements; differences: every register in locals instead of the 4-6 most
used, loaded lazily; no trust in callee-saved registers after a call; every flag definition writes both forms instead of
a per-definition packing plan.

Files: this one is the pass (plan(), apply(), Stats); locals_text.py reads a statement's text (register, flag and call
forms, escapes); locals_flow.py is the statement graph and its data flows (dirty, valid, loops, liveness);
locals_rewrite.py writes one statement on the locals with its syncs; locals_lean.py is the module-wide flag summary of
'lean'; locals_vec.py is the part about the vector registers.
"""
import re

from . import locals_vec as vecmod
from .locals_flow import cfg, cycles, dirty_flow, dirty_out, live_after, vout
from .locals_lean import HELD, LeanStmt, flag_flow, held_targets, holds, summarize
from .locals_rewrite import FX_DEF, RELOAD_F, load_stmt, rewrite, store_stmt
from .locals_text import (CALL_C, CONTROL, CTX, ENTRY, KINDS, LABEL_DISPATCH, MIDHOOK, ODD_REG, P, REG, TAILCALL_NAMES, VB,
                          WRITE, Odd, calls_out, conditional_escape, escapes, flag_effect, plain_targets)

LEAN = 'lean'


def plan(stmts, pads=(), flags='exact', entry=None, table=None, flow=None, vec=None):
    """-> (texts, decl, Stats) with the locals rewrite applied; raises Odd when the function must stay as it is.
    stmts: [(pc or None, text)] in order; pads: landing pad addresses (entered from the resume switch).
    'lean': entry is the function's address, table the program's flag table (solve()), flow: what summarize() kept of
    flag_flow() for these statements (None: follow it here). vec: None, or 'on' / 'check': the vector registers go to
    locals too (raises locals_vec.VOdd where they cannot: apply() then plans the function without them)."""
    texts = [t for _, t in stmts]
    for t in texts:
        if LABEL_DISPATCH in t:
            raise Odd('unresolved br')
        if ODD_REG.search(t):
            raise Odd('register by address or computed index')
    if vec:
        stmts = [(pc, vecmod.canon(t)) for pc, t in stmts]
    texts, index, succ, falls, roots = cfg(stmts, pads)
    n = len(texts)

    regs = sorted({int(m.group(1)) for t in texts for m in REG.finditer(t)})
    writes = [{int(m.group(1)) for m in WRITE.finditer(t)} for t in texts]
    # registers a statement reads: every mention that is not the target of a plain `=` (a compound one reads too)
    reads = [{int(m.group(1)) for m in REG.finditer(t)} - plain_targets(t) for t in texts]
    vregs = []
    if vec:                                        # vector registers: what each statement reads before writing, and writes
        # (those the function names only as an argument of a lane-by-lane helper stay in the Ctx: locals_vec.direct)
        local = set().union(*[vecmod.direct(t) for t in texts])
        for i, t in enumerate(texts):
            # a lane write's (or a helper destination's) event is placed at its mention, so an escape after it in the same
            # statement (`c->v[0].d[0] = guest_mrs(c, ...)`) would reload the register over the write and leave it clean;
            # the lifter emits no such form today (only a mid-function hook's or inline site's call ahead of the write)
            outs = calls_out(t) + tuple(m.start() for m in re.finditer(r'\breturn;', t))
            if outs and any(k == vecmod.M and any(o > s for o in outs) for s, k, _ in vecmod.events(t)):
                raise vecmod.VOdd('vector register written ahead of an escape in one statement')
            vr, vw = vecmod.access(t)
            reads[i] |= {VB + r for r in vr if r in local}
            writes[i] |= {VB + r for r in vw if r in local}
        vregs = sorted({r for s in reads + writes for r in s if r >= VB})
        regs += vregs
    esc = [escapes(t) for t in texts]
    fx = [flag_effect(t) for t in texts]
    for t, w in zip(texts, writes):
        # writes are taken as done on every path through their statement; the only control flow the lifter puts in
        # front of a register write is a mid-function hook's `if (...) return;`
        if w and CONTROL.search(MIDHOOK.sub('', t)):
            if all(r >= VB for r in w):            # only vector registers (cxx_neon's lane loops): those stay in the Ctx
                raise vecmod.VOdd('vector register write under control flow')
            raise Odd('register write under control flow')
    for t, e in zip(texts, esc):
        if e and conditional_escape(t):
            raise Odd('escape under control flow')
    lean = [None] * n
    if flags == LEAN:                              # what each call, return and tail exit does with F (flag_flow, solve)
        obs, sites, isites = flow or flag_flow(texts, succ, roots, falls, index)[:3]
        nin, kills = table.nin, table.kills
        out_self = table.nout(entry)
        lean = [LeanStmt(out_self, table) for _ in range(n)]
        for i, j, g in sites:
            # take F back from the Ctx after the call when something looks at what the call leaves before a definition;
            # store it in front when the callee may read it, or may leave it as it found it (not KILLS) and F is taken
            # back after
            ra = holds(obs.get(('c', i, j), ()), nin, out_self, table.ind_in, kills)
            lean[i].calls.append((nin(g) or (ra and not kills(g)), ra))
        for i, j in isites:
            ra = holds(obs.get(('i', i, j), ()), nin, out_self, table.ind_in, kills)
            lean[i].icalls.append((table.ind_in or ra, ra))
    # what each statement's syncs leave (rewrite's `after`): None, or ('all' | 'eager', registers written after them);
    # reload_f: its rewrite reloads F from the Ctx (an escape other than a tail exit; in 'aapcs' also not a lifted call),
    # def_last: ... and a flag definition follows the last such reload in its text
    probe = [rewrite(t, regs, (), (), P, True, True, flags, lean[i]) if e else ('', None) for i, (t, e) in enumerate(zip(texts, esc))]
    reload_f = [RELOAD_F in p for p, _ in probe]
    def_last = [bool(FX_DEF.search(p[p.rfind(RELOAD_F):])) for p, _ in probe]
    info = [a for _, a in probe]

    # dirty registers on entry to each statement (may: union over predecessors). Not reached in the flow: none.
    # force[i]: vector registers stored into the Ctx at the start of statement i (below)
    force = [set() for _ in range(n)]
    dirty = dirty_flow(n, roots, succ, writes, info, force)

    # Registers in locals are loaded lazily: before a statement that reads one whose local is not valid on every path
    # (must: intersection over predecessors), the local is loaded from the Ctx, which is then current because the
    # register is not dirty on any path. A register that is dirty on one path and not valid on another (written in
    # one branch, untouched in the other, then read or spilled) is "eager": loaded at the entry and after every call,
    # so its local is always valid. Iterate until no such conflict is left.
    preds = [[] for _ in range(n)]
    for i, s in enumerate(succ):
        for j in s:
            preds[j].append(i)
    allr = set(regs)
    eager = set()
    rel = lambda j: eager                          # the registers loaded again after the lifted call(s) of statement j
    if flags == LEAN:
        # only those an instruction may read before writing them, or a spill may store, after the call: the others'
        # locals are never looked at before they are written again (liveness, below). A statement with two lifted
        # calls reloads them all (the first call's reload would have to cover the second's spill).
        many = [sum(1 for m in CALL_C.finditer(t) if TAILCALL_NAMES.match(m.group(1).split('::')[-1])) > 1 for t in texts]
        live = live_after(succ, reads, writes, [dirty[i] if esc[i] else set() for i in range(n)])
        rel = lambda j: eager if many[j] else (eager & live[j])
    # Vector registers: an eager one is loaded (16 bytes) after every call where it is live, and a register written in a
    # branch that later joins one where it was not (a loop, then the calls after it) is live wherever a later spill may
    # store it. Where no such predecessor is inside a loop, the register is rather stored into the Ctx on the way into
    # the join from each predecessor where it is dirty (at that statement's start: it does not write the register, so
    # the register is dirty and valid there): one store per pass over that edge, and the register is clean at the join,
    # so it is loaded after no call it is not read after. A predecessor inside a loop (a store on every pass), or one
    # that writes the register, keeps the eager load. A register may end up both: stored before some joins and eager.
    loops = None
    noforce = set()                                # registers a store before a join was found invalid for: eager only

    def valid_flow(root_preds):
        """(valid, loads): the registers whose local is valid on entry to each statement, and those it loads. A root
        (statement 0, a landing pad) is entered with the eager registers loaded; root_preds: also the paths that reach
        it in the flow (a call's fall-through into a pad), where an eager register a call left stale (not live after it,
        so not reloaded: lean) is not valid."""
        valid = [set(allr) for _ in range(n)]
        for r in roots:
            valid[r] = set(eager)
        loads = [set() for _ in range(n)]
        changed = True
        while changed:
            changed = False
            for i in range(n):
                if i in roots:
                    vin = set(eager)
                    if root_preds and preds[i]:
                        vin &= set.intersection(*[vout(j, valid, loads, writes, info, rel(j), allr) for j in preds[i]])
                elif preds[i]:
                    vin = set.intersection(*[vout(j, valid, loads, writes, info, rel(j), allr) for j in preds[i]])
                else:
                    vin = set(eager)                   # not reached in the flow
                if vin != valid[i]:
                    valid[i] = vin
                    changed = True
                ld = reads[i] - vin
                if ld != loads[i]:
                    loads[i] = ld
                    changed = True
        return valid, loads

    while True:
        valid, loads = valid_flow(False)
        # A store at the start of p needs the local valid on every path into p, not only where it is dirty (after a call
        # that does not reload it, it is clean and stale), the paths into a landing pad included (where the flow above
        # takes the pad's own entry only, as the loads may): otherwise the store is dropped and the register made eager.
        gvalid = valid_flow(True)[0] if any(force) else valid
        bad = [(p, r) for p in range(n) for r in force[p] if r not in gvalid[p]]
        conflict, spilled = set(), bool(bad)
        for p, r in bad:
            force[p].discard(r)
            noforce.add(r)
        for i in range(n) if not bad else ():
            for r in dirty[i] - valid[i] - eager:
                if r >= VB and r not in noforce:
                    if loops is None:
                        loops = cycles(succ)
                    ps = [p for p in preds[i] if r in dirty_out(p, dirty, writes, info, force)]
                    if ps and all(info[p] is None and r not in writes[p] and loops[p] < 0 for p in ps):
                        for p in ps:
                            force[p].add(r)
                        spilled = True
                        continue
                conflict.add(r)
        if not conflict and not spilled:
            break
        eager |= conflict
        if spilled:
            while True:                            # a store only where the register is still dirty (and so valid)
                dirty = dirty_flow(n, roots, succ, writes, info, force)
                stale = [p for p in range(n) if force[p] - dirty[p]]
                if not stale:
                    break
                for p in stale:
                    force[p] &= dirty[p]
            if flags == LEAN:
                live = live_after(succ, reads, writes, [dirty[i] if esc[i] else set() for i in range(n)])

    # kinds of the flag definitions reaching each statement ('call': a call since then, for stats only)
    reach = [None] * n
    work = []
    for r in roots:
        if reach[r] is None:
            reach[r] = {ENTRY}
            work.append(r)
    while work:
        i = work.pop()
        reads, kind, always = fx[i]
        out = set(reach[i])
        if reload_f[i]:
            out = {CTX}                            # the runtime ran: F reloaded from the Ctx
        if kind and (def_last[i] or not reload_f[i]):  # (a definition before the reload went to the Ctx and came back)
            out = {kind} if always else (out | {kind})
        elif info[i] is not None and info[i][0] == 'eager':
            out = out | {'call'}
        for s in succ[i]:
            if reach[s] is None or not out <= reach[s]:
                reach[s] = (reach[s] or set()) | out
                work.append(s)
    for i in range(n):
        if reach[i] is None:
            reach[i] = {P}                         # not reached in the flow

    st = Stats()
    out_texts = []
    for i, t in enumerate(texts):
        reads, kind, _ = fx[i]
        mode = None
        if reads:
            ks = reach[i] - {'call'}
            mode = next(iter(ks)) if len(ks) == 1 and ks <= set(KINDS) else P
            if reload_f[i]:
                mode = P                           # F was reloaded inside this statement: the operands are not its flags
            st.reads += 1
            st.operand += mode != P
            st.after_call += 'call' in reach[i]
            st.entry_reads += ENTRY in reach[i]
            if ENTRY in reach[i] or 'call' in reach[i]:
                st.where.append((stmts[i][0], 'entry' if ENTRY in reach[i] else 'call'))
        # F differs from the Ctx's flags only after a definition: publish at an exit only then
        publish = bool(kind) or bool(reach[i] - {CTX, ENTRY, 'call'})
        pre = ''.join(load_stmt(r) + ' ' for r in sorted(loads[i])) + ''.join(store_stmt(r) + ' ' for r in sorted(force[i]))
        st.vforced += len(force[i])
        # 'check': at each sync, the vector locals taken to equal the Ctx there (valid, not dirty) are compared with it
        check = (entry or 0, stmts[i][0] or entry or 0, valid[i] | loads[i]) if vec == 'check' and vregs else None
        text = pre + rewrite(t, regs, dirty[i] - force[i], sorted(rel(i)), mode, esc[i], publish, flags, lean[i], st, check)[0]
        out_texts.append(vecmod.typed(text) if vregs else text)
    decl = ''
    xeager = [r for r in sorted(eager) if r < VB]
    if xeager:
        decl += 'uint64_t ' + ', '.join('x%d = c->x[%d]' % (r, r) for r in xeager) + '; '
    lazy = [r for r in regs if r not in eager and r < VB]
    if lazy:
        decl += 'uint64_t ' + ', '.join('x%d' % r for r in lazy) + '; '
    decl += 'NxF F = {c->N, c->Z, c->C, c->V, 0, 0};'
    veager = [r for r in sorted(eager) if r >= VB]
    vlazy = [r for r in vregs if r not in eager]
    if veager:
        decl += ' NxV ' + ', '.join('v%d = c->v[%d]' % (r - VB, r - VB) for r in veager) + ';'
    if vlazy:
        decl += ' NxV ' + ', '.join('v%d' % (r - VB) for r in vlazy) + ';'
    if vec == 'check' and vregs:
        decl += ' { static uint8_t nx_vs_; if (!nx_vs_) { nx_vs_ = 1; nx_vcheck_entered(); } }'
    st.eager = len(xeager)
    st.lazy = len(lazy)
    st.funcs = 1
    st.vfuncs = int(bool(vregs))
    st.veager = len(veager)
    st.vlazy = len(vlazy)
    return out_texts, decl, st


class Stats:
    def __init__(self):
        self.funcs = self.reads = self.operand = self.after_call = self.entry_reads = 0
        self.where = []               # (pc, 'entry' | 'call') of those reads
        self.eager = self.lazy = 0     # registers loaded at the entry / on first use
        self.left = {}                # functions left as they were: reason -> count
        # lifted calls that come back / of them with F stored in front, F loaded after; returns / with F stored;
        # registers loaded again after those calls (sum)
        self.calls = self.call_pub = self.call_reload = self.rets = self.ret_pub = self.reloads = 0
        # vector registers (vec_locals): functions with some in locals, those loaded at the entry / on first use, functions
        # that keep them in the Ctx (reason -> count), self-checks emitted
        self.vfuncs = self.veager = self.vlazy = self.vchecks = self.vforced = 0
        self.vleft = {}

    def leave(self, reason):
        self.left[reason] = self.left.get(reason, 0) + 1

    def vleave(self, reason):
        self.vleft[reason] = self.vleft.get(reason, 0) + 1

    def add(self, o):
        self.funcs += o.funcs
        self.reads += o.reads
        self.operand += o.operand
        self.after_call += o.after_call
        self.entry_reads += o.entry_reads
        self.where += o.where
        self.eager += o.eager
        self.lazy += o.lazy
        self.calls += o.calls
        self.call_pub += o.call_pub
        self.call_reload += o.call_reload
        self.rets += o.rets
        self.ret_pub += o.ret_pub
        self.reloads += o.reloads
        for k, v in o.left.items():
            self.left[k] = self.left.get(k, 0) + v
        self.vfuncs += o.vfuncs
        self.veager += o.veager
        self.vlazy += o.vlazy
        self.vchecks += o.vchecks
        self.vforced += o.vforced
        for k, v in o.vleft.items():
            self.vleft[k] = self.vleft.get(k, 0) + v

    def lines(self, name, mode):
        """The lift log's lines for one module."""
        out = ['%s: locals (%s) in %d functions; flag reads %d: from operands %d, may see the entry flags %d, may see a callee flags %d'
               % (name, mode, self.funcs, self.reads, self.operand, self.entry_reads, self.after_call),
               '  registers in locals: %d loaded at the entry, %d on first use' % (self.eager, self.lazy),
               '  lifted calls %d: flags stored in front %d, loaded after %d, registers loaded after %.2f on average; returns %d: flags stored %d'
               % (self.calls, self.call_pub, self.call_reload, self.reloads / float(self.calls or 1), self.rets, self.ret_pub),
               '  left as they were: %d functions (%s)' % (sum(self.left.values()),
                                                           ', '.join('%s %d' % kv for kv in sorted(self.left.items())) or 'none')]
        if self.vfuncs or self.vleft:
            out.append('  vector registers in locals in %d functions: %d loaded at the entry, %d on first use, %d stored before a '
                       'join; self-checks %d; kept in the Ctx: %d functions (%s)'
                       % (self.vfuncs, self.veager, self.vlazy, self.vforced, self.vchecks, sum(self.vleft.values()),
                          ', '.join('%s %d' % kv for kv in sorted(self.vleft.items())) or 'none'))
        if self.where:
            out.append('  those reads: ' + ' '.join('%x(%s)' % (pc or 0, k) for pc, k in sorted(self.where, key=lambda w: w[0] or 0)[:40]))
        return out


def apply(lines, trailer, pads, mode, stats, skip=None, entry=None, table=None, summaries=None, held=None, flows=None,
          vec=None):
    """The statements [(pc, text)] of one function and its closing statement on the locals: (lines, trailer, declarations),
    or None when the function stays as it is (`skip`: the caller's reason, else plan's). stats: Stats, updated.
    'lean' needs the program's flag table (solve()); without one this is the summary pass: the function's summary goes
    into `summaries` (entry -> summarize()) and its text stays as it is. held: for a function whose unresolved brs
    take no table arithmetic (jumptables.bound_dispatch), the code addresses the module holds in its data (the driver's
    held_code()): the summary is then the one with the dispatch limited by held_targets(), and summaries[HELD, entry]
    = (the other statements' addresses, the summary without the limit) lets the driver check the limit against every
    function's literals (check_held()). flows: {entry: the flag flow of the summary pass} ('lean'), filled by the
    summary pass and read by the rewrite (the same statements give the same flow: it is not followed twice).
    vec: None or 'off', 'on' or 'check' (config.py vec_locals): the vector registers in locals as well, where plan() can."""
    if mode == LEAN and table is None:
        stmts = lines + [(None, trailer)]
        if held is None:
            summaries[entry] = summarize(stmts, pads, keep=flows, entry=entry)
        else:
            reach = held_targets(stmts, held)
            summaries[entry] = summarize(stmts, pads, reach)
            others = frozenset(pc for pc, _ in lines) - reach
            summaries[HELD, entry] = (others, summarize(stmts, pads) if others else None)
        return None
    if skip:
        stats.leave(skip)
        return None
    flow = (flows or {}).get(entry)
    try:
        try:
            texts, decl, st = plan(lines + [(None, trailer)], pads, mode, entry, table, flow, vec if vec != 'off' else None)
        except vecmod.VOdd as e:                   # the vector registers stay in the Ctx; the rest as it would be
            stats.vleave(str(e))
            texts, decl, st = plan(lines + [(None, trailer)], pads, mode, entry, table, flow)
    except Odd as e:
        stats.leave(str(e))
        return None
    stats.add(st)
    return [(pc, t) for (pc, _), t in zip(lines, texts)], texts[-1], decl
