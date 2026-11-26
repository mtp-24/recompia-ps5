# SPDX-License-Identifier: GPL-3.0-or-later
"""What the locals rewrite (locals.py) reads out of one lifted statement's text: the patterns of the register, flag and
call forms the lifter writes, the flag effect of a statement, the calls that hand the Ctx to other code, and the statement
forms the rewrite does not handle (Odd)."""
import functools
import re

REG = re.compile(r'c->x\[(\d+)\]')
WRITE = re.compile(r'c->x\[(\d+)\]\s*(?:[-+*/%&|^]|<<|>>)?=(?!=)')
# a register used other than by value: its address taken (a unary &: one that follows no operand; `a & c->x[1]` is an AND),
# a computed index, ++ / --
ODD_REG = re.compile(r'(?:^|[(,=;{}?:!~+\-*/%<>|^&])\s*&\s*c->x\b|c->x\[(?!\d+\])|c->x\[\d+\]\s*(?:\+\+|--)|(?:\+\+|--)\s*c->x\[')
GOTO = re.compile(r'goto L_([0-9a-f]+);')
LABEL_DISPATCH = 'L_dispatch'

# flag helpers that take the Ctx (ctx.h, cxx.h); rewritten to take F
FLAG_CALL = re.compile(r'\b(?:nx::)?(adds64|adds32|subs64|subs32|logic64|logic32|set_nzcv|get_nzcv|cond|fcmp)\b(\s*<[^<>()]*>)?\(c\b')
FLAG_RAW = re.compile(r'c->([NZCV])\b')
FLAG_DEF_NAMES = ('adds64', 'adds32', 'subs64', 'subs32', 'logic64', 'logic32', 'set_nzcv', 'fcmp')

# helpers taking the Ctx that touch neither X registers nor NZCV (exclusive monitor, vector registers): no sync needed (with
# vector locals, locals_vec.canon() has turned v_tbl / v_ldn / v_stn into forms that take the locals before this is asked)
SAFE = frozenset(['ldxr', 'stxr', 'clrex', 'ldxp', 'stxp', 'ldxp128', 'stxp32', 'stxp64', 'stx8', 'stx16', 'stx32', 'stx64',
                  'v_tbl', 'v_ldn', 'v_stn', 'stx_diag'])
# a call that passes the Ctx: NAME(c, ... ) or NAME(c)
CALL_C = re.compile(r'\b((?:[A-Za-z_]\w*::)*[A-Za-z_]\w*)\s*(<[^<>()]*>)?\(c\s*[,)]')
# calls that do not pass the Ctx but end in the runtime's crash report
NO_CTX_ESCAPE = re.compile(r'\b(guest_trap|guest_unimpl)\s*\(')
# statements after which control never falls through to the next one (exact forms only: a wrong match would be unsafe)
TERMINAL = re.compile(r'^(?:return;|goto L_[0-9a-f]+;|\{ (?:[fh]_\w+\(c\)|u_[0-9a-f]+\(c, 0\)|call_indirect\(c, [^;{}]*\)); return; \})$')
# calls that leave for good when followed by `return;` (tail exits: publish the flags, no reload)
TAILCALL_NAMES = re.compile(r'^(?:[fhu]_\w+|call_indirect)$')

# the same calls inside a tail exit (`<call>; return;`): what is left of a statement without them has only escapes that come back
TAIL_EXIT = re.compile(r'(?:[fhu]_\w+\(c(?:, 0)?\)|call_indirect\(c, [^;{}]*\));\s*return;')


# Register keys of the data flow (locals.py, locals_flow.py): X register n (SP = 31) is n, vector register n is VB + n.
VB = 64


# a call of a lifted function of this module whose address the lifter knows (f_<addr>, or u_<addr> of a two-entry one)
DIRECT = re.compile(r'^[fu]_([0-9a-f]+)$')
# runtime calls that run no lifted code on this thread and leave the Ctx's NZCV as they found it (lean: the flags after
# them are the ones published in front of them). The site hooks run guest code only through the game layer's call helper,
# which restores the whole Ctx; no runtime or game-layer code writes c->N/Z/C/V (see locals_lean.py).
FLAT_RUNTIME = frozenset(['guest_svc', 'guest_mrs', 'guest_msr', 'guest_trap', 'guest_unimpl', 'nx_site_midhook',
                          'nx_site_inline', 'nx_hook_entry'])

KINDS = ('add64', 'sub64', 'add32', 'sub32', 'logic64', 'logic32')
P = 'p'           # packed flags only (CCMP, FCMP, MSR NZCV, ADCS / SBCS)
CTX = 'ctx'       # F equals the Ctx's flags (a reload after the runtime ran); read packed
ENTRY = 'entry'   # F equals the flags the function was entered with (from the Ctx); read packed


def close_paren(text, i):
    """Index just past the parenthesis that closes the one at text[i]."""
    depth = 0
    for j in range(i, len(text)):
        ch = text[j]
        if ch == '(':
            depth += 1
        elif ch == ')':
            depth -= 1
            if depth == 0:
                return j + 1
    raise ValueError('unbalanced parentheses: ' + text)


def call_args(text, i):
    """Top-level argument strings of the call whose '(' is at text[i], and the index past its ')'."""
    end = close_paren(text, i)
    out, depth, start = [], 0, i + 1
    for j in range(i + 1, end - 1):
        ch = text[j]
        if ch in '([{':
            depth += 1
        elif ch in ')]}':
            depth -= 1
        elif ch == ',' and depth == 0:
            out.append(text[start:j].strip())
            start = j + 1
    out.append(text[start:end - 1].strip())
    return out, end


# The statements repeat: the same instruction with the same registers is lifted once for every place it appears (68% of
# main's statements are a text the module has already produced, and the commonest ones appear thousands of times). What
# the analysis below reads out of a statement's text is a function of that text alone, and the summary pass reads every
# statement's calls, escapes and flag effects (a third of its time), so it is remembered. Bounded: a module has millions
# of distinct texts, and an unbounded memo in every worker process would hold them all.
MEMO = 1 << 13


@functools.lru_cache(maxsize=MEMO)
def flag_effect(text):
    """(reads flags, kind written or None, written on every path) of one statement's original text."""
    reads = bool(FLAG_RAW.search(text))
    defs = []
    for m in FLAG_CALL.finditer(text):
        name = m.group(1)
        if name in ('cond', 'get_nzcv'):
            reads = True
            continue
        if name in ('adds64', 'adds32'):
            args, _ = call_args(text, m.end() - 2)
            cin = args[3] if len(args) == 4 else ''
            if cin == '0':
                defs.append('add' + name[4:])
            elif cin == '1':
                defs.append('sub' + name[4:])
            else:                                  # ADCS / SBCS: carry in from the flags
                reads = True
                defs.append(P)
        elif name in ('subs64', 'subs32'):
            defs.append('sub' + name[4:])
        elif name in ('logic64', 'logic32'):
            defs.append('logic' + name[5:])
        else:                                      # set_nzcv, fcmp
            defs.append(P)
    if not defs:
        return reads, None, False
    kind = defs[0] if len(defs) == 1 else P
    always = len(defs) == 1 and 'if (' not in text and '?' not in text
    return reads, kind, always


@functools.lru_cache(maxsize=MEMO)
def calls_out(text):
    """Where the statement calls code that can see the Ctx: the text offsets of every call that takes it and is not a
    helper known to touch neither registers nor flags, and of the traps."""
    out = [m.start() for m in NO_CTX_ESCAPE.finditer(text)]
    for m in CALL_C.finditer(text):
        name = m.group(1).split('::')[-1]
        if not (name in SAFE or name in FLAG_DEF_NAMES or name in ('cond', 'get_nzcv')):
            out.append(m.start())
    return tuple(out)


@functools.lru_cache(maxsize=MEMO)
def escapes(text):
    """Whether the statement hands the Ctx to other code (and so needs a sync)."""
    return bool(calls_out(text)) or 'return;' in text


def conditional_escape(text):
    """Whether an escape that comes back (not a tail exit) may sit under control flow (some comes before it in the
    statement): its sync would run on one path only, which the per-statement data flow does not model. A mid-function
    hook's call is the condition itself: it always runs."""
    rest = TAIL_EXIT.sub('', MIDHOOK.sub('nx_site_midhook(c, 0);', text))
    return any(CONTROL.search(rest[:i]) or '?' in rest[:i] for i in calls_out(rest))


class Odd(Exception):
    """A statement form the rewrite does not handle: the function stays as it is (the text is the reason)."""


PLAIN_TARGET = re.compile(r'c->x\[(\d+)\]\s*=(?!=)')
CONTROL = re.compile(r'\bif \(|\belse\b|\bswitch \(|\bfor \(|\bwhile \(')
MIDHOOK = re.compile(r'if \(nx_site_midhook\(c, 0x[0-9a-f]+ULL\)\) return;')


def plain_targets(text):
    """Registers whose every mention in text is the target of a plain `=` (written, not read)."""
    targets = {int(m.group(1)) for m in PLAIN_TARGET.finditer(text)}
    counts = {}
    for m in REG.finditer(text):
        counts[int(m.group(1))] = counts.get(int(m.group(1)), 0) + 1
    plain = {}
    for m in PLAIN_TARGET.finditer(text):
        plain[int(m.group(1))] = plain.get(int(m.group(1)), 0) + 1
    return {r for r in targets if plain[r] == counts[r]}


def assign_end(text, i):
    """Index of the end of the assignment whose right-hand side starts at text[i]: the first ; or , at its own
    bracket depth, or the bracket that closes around it."""
    depth = 0
    for j in range(i, len(text)):
        ch = text[j]
        if ch in '([{':
            depth += 1
        elif ch in ')]}':
            if depth == 0:
                return j
            depth -= 1
        elif ch in ';,' and depth == 0:
            return j
    return len(text)
