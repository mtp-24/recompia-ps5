# SPDX-License-Identifier: GPL-3.0-or-later
"""The text rewrite of the locals pass (locals.py): one statement on the locals, with the syncs with the Ctx around every
call and return that hands the Ctx to other code."""
import re

from . import locals_vec as vecmod
from .locals_text import (CALL_C, DIRECT, FLAG_CALL, FLAG_DEF_NAMES, FLAG_RAW, NO_CTX_ESCAPE, P, REG, SAFE, TAILCALL_NAMES,
                          VB, Odd, assign_end, close_paren)


def load_stmt(r):
    return ('x%d = c->x[%d];' % (r, r)) if r < VB else ('v%d = c->v[%d];' % (r - VB, r - VB))


def store_stmt(r):
    return ('c->x[%d] = x%d;' % (r, r)) if r < VB else ('c->v[%d] = v%d;' % (r - VB, r - VB))


PUBLISH = 'c->N = F.N; c->Z = F.Z; c->C = F.C; c->V = F.V; '
RELOAD_F = ' F.N = c->N; F.Z = c->Z; F.C = c->C; F.V = c->V;'


FX_DEF = re.compile(r'\bfx_(?:%s)\b' % '|'.join(FLAG_DEF_NAMES))
LOCAL_READ = re.compile(r'(?<![\w.>\[])x\d+\b(?!\s*=(?!=))')
LOCAL_WRITE = re.compile(r'(?<![\w.>\[])x(\d+)\s*(?:[-+*/%&|^]|<<|>>)?=(?!=)')


def rewrite(text, regs, dirty, eager, mode, escape, publish=True, flags='exact', lean=None, count=None, check=None):
    """-> (text, after): the statement on the locals (registers and flags renamed, syncs around every escaping call and
    return) and what its last non-tail sync leaves: None (no sync), or ('all' | 'eager', registers written after it).
    dirty: registers that may differ from the Ctx on entry; eager: the registers reloaded after a lifted call (every
    register is reloaded after other escapes). lean: LeanStmt ('lean' mode); count: Stats to count the syncs in.
    check: None, or (function entry, statement address, registers whose local is valid on entry): at each sync, the
    vector registers valid and not dirty there are compared with the Ctx (nx_vcheck, locals.h)."""
    # 1. flags: helper calls take F; reads use the chosen mode
    def flag_sub(m):
        name, targs = m.group(1), m.group(2) or ''
        if name == 'cond':
            return ('fx_cc_%s(F' % mode) if mode != P else 'fx_cond(F'
        return 'fx_%s%s(F' % (name, targs)
    text = FLAG_CALL.sub(flag_sub, text)
    text = FLAG_RAW.sub(lambda m: 'F.' + m.group(1), text)
    # 2. registers
    text = REG.sub(lambda m: 'x' + m.group(1), text)
    vec = bool(regs) and regs[-1] >= VB
    if vec:
        vl = {r - VB for r in regs if r >= VB}
        text = vecmod.VREG.sub(lambda m: ('v' + m.group(1)) if int(m.group(1)) in vl else m.group(0), text)
    if not escape:
        return text, None
    pub = PUBLISH if publish else ''
    rl_all = ''.join(' ' + load_stmt(r) for r in regs)
    rl_eager = ''.join(' ' + load_stmt(r) for r in eager)
    valid = set(check[2]) if check else None
    # 3. syncs, in text order: every escaping call and every return; register writes in between grow the dirty set
    sites = []
    for m in CALL_C.finditer(text):
        name = m.group(1).split('::')[-1]
        if name in SAFE or name.startswith('fx_'):
            continue
        sites.append((m.start(), 1, name))
    for m in NO_CTX_ESCAPE.finditer(text):
        sites.append((m.start(), 1, m.group(1)))
    for m in re.finditer(r'\breturn;', text):
        sites.append((m.start(), 1, 'return'))
    for m in LOCAL_WRITE.finditer(text):
        # the write happens after its right-hand side: `x0 = (({ ...; auto r_ = guest_mrs(c, ...); reload; r_; }))`
        # stores x0 after the escape's sync, so it is dirty after it (placed at the assignment's start, the reload
        # dropped it from the dirty set and the next call reloaded the stale Ctx value)
        sites.append((assign_end(text, m.end()), 0, int(m.group(1))))
    if vec:
        sites += [(p, 0, VB + r) for p, kind, r in vecmod.events(text, renamed=True) if kind != vecmod.R]
    sites.sort()
    d = set(dirty)
    after = None
    out, pos = [], 0
    k = ki = 0                                     # lean: index of the next direct call / call_indirect
    for start, is_site, name in sites:
        if not is_site:
            d.add(name)
            if valid is not None:
                valid.add(name)
            if after is not None:
                after[1].add(name)
            continue
        if start < pos:                            # the return of a tail exit, consumed with its call
            continue
        sp = ''.join(store_stmt(r) + ' ' for r in sorted(d))
        if valid is not None:
            chk = sorted(r for r in valid - d if r >= VB)
            sp = ''.join('nx_vcheck(c, v%d, %d, 0x%xULL, 0x%xULL); ' % (r - VB, r - VB, check[0], check[1]) for r in chk) + sp
            if count is not None:
                count.vchecks += len(chk)
        out.append(text[pos:start])
        if name == 'return':
            p = pub if (lean.ret if lean else flags != 'aapcs') else ''
            out.append('{ %s%sreturn; }' % (sp, p))
            pos = start + len('return;')
            if count is not None:
                count.rets += 1
                count.ret_pub += bool(p)
            continue
        end = close_paren(text, text.index('(', start))
        call = text[start:end]
        tail = re.match(r'\s*;\s*return;', text[end:])
        stmt = re.match(r'\s*;', text[end:]) and _stmt_start(text, start)
        lifted = bool(TAILCALL_NAMES.match(name))
        direct = DIRECT.match(name)
        if tail and lifted:                        # tail exit: spill, publish the flags, leave
            h = int(direct.group(1), 16) if direct else None
            p = pub if not (lean and direct) or lean.table.nin(h) or (lean.ret and not lean.table.kills(h)) else ''
            out.append('{ %s%s%s; return; }' % (sp, p, call))
            pos = end + tail.end()
            continue
        if stmt and lifted:                        # a call of a lifted function: only it can change registers
            if lean:                               # flag_flow: per known callee; through call_indirect as 'exact'
                pb, rf = lean.calls[k] if direct else lean.icalls[ki]
                k, ki = k + bool(direct), ki + (not direct)
            else:
                pb = rf = flags != 'aapcs'         # AAPCS64: a callee neither reads nor leaves flags
            out.append('{ %s%s%s;%s%s }' % (sp, pub if pb else '', call, rl_eager, RELOAD_F if rf else ''))
            if count is not None:
                count.calls += 1
                count.call_pub += bool(pub and pb)
                count.call_reload += rf
                count.reloads += len(eager)
            after = ('eager', set())
        elif stmt:                                 # the runtime: it may read or change anything
            out.append('{ %s%s%s;%s%s }' % (sp, pub, call, rl_all, RELOAD_F))
            after = ('all', set())
        else:                                      # the call's value is used: a statement expression (clang)
            out.append('({ %s%sauto r_ = %s;%s%s r_; })' % (sp, pub, call, rl_all, RELOAD_F))
            after = ('all', set())
        pos = end + (re.match(r'\s*;', text[end:]).end() if stmt else 0)
        d = set()
        if valid is not None:
            valid = set(eager) if after[0] == 'eager' else set(regs)
        if after[0] == 'eager' and LOCAL_READ.search(text[pos:]):
            raise Odd('register read after a call in one statement')   # only the eager registers were loaded again
        if after[0] == 'eager' and vec and vecmod.VLOCAL.search(text[pos:]):
            raise vecmod.VOdd('vector register named after a call in one statement')
    out.append(text[pos:])
    return ''.join(out), after


def _stmt_start(text, i):
    """Whether the call at text[i] starts a statement (its value is not used): after ; { } else, or after the condition
    of an if (not after a cast)."""
    j = i - 1
    while j >= 0 and text[j] == ' ':
        j -= 1
    if j < 0 or text[j] in ';{}' or text[max(0, j - 3):j + 1] == 'else':
        return True
    if text[j] != ')':
        return False
    depth = 0
    for k in range(j, -1, -1):
        if text[k] == ')':
            depth += 1
        elif text[k] == '(':
            depth -= 1
            if depth == 0:
                return text[max(0, k - 3):k].rstrip().endswith('if')
    return False
