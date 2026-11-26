# SPDX-License-Identifier: GPL-3.0-or-later
"""What a lifted statement does with the vector registers: the part of locals.py's rewrite that is about v0..v31.

locals.py keeps the vector registers in locals `vN` (V128) the way it keeps the X registers, with the same data flow
(GameConfig.vec_locals). This module reads one statement's text for it: which registers it reads before writing them and
which it writes (access()), where each write happens (events(), for the syncs inside a statement), and it turns the
helpers that index c->v themselves into forms that take the registers (canon()).

A register is named in a statement's text as c->v[N] in one of these ways (the lifter's emitters, lift/a64.py and
lift/tier2/*.py):
  c->v[N] = expr;            the whole register written (plain write: the old value is not read, unless the write is under
                             control flow in its statement, where it may not happen)
  c->v[N].f[k] = expr        one lane written: the other lanes are kept (read and written)
  c->v[N].f[k], c->v[N]      read
  &c->v[N]                   passed to a helper (neon.h, ctx.h): the helper's parameter says what it does with it (VPTR: the
                             headers declare a source `const V128 *`, the destination `V128 *`); a helper not in VPTR may do
                             anything (read and written)
  c->v[N] as an argument     by value or const reference (VALUE_ARGS); in any other call it may be bound to a reference:
                             read and written
Anything else (a computed index, an address of a lane, ++ / --, a reference bound to a register) is a form the rewrite does
not know: VOdd, and the function keeps its vector registers in the Ctx (its X registers and flags still go to locals).

Helpers that take the Ctx and index c->v themselves (v_tbl, v_ldn, v_stn, neon.h) are rewritten to their forms that take
the registers (v_tbl_p, v_ldn_p, v_stn_p): the register numbers are literals, so the registers they read and write are
named in the text like any other.
"""
import functools
import re

from .locals_text import assign_end

VREG = re.compile(r'c->v\[(\d+)\]')
VLOCAL = re.compile(r'(?<![\w.>])v(\d+)\b')           # a register's local after the rewrite
ODD_V = re.compile(r'c->v(?!\[\d+\])|&\s*c->v\[\d+\]\s*\.|c->v\[\d+\][^;,()]{0,24}?(?:\+\+|--)|(?:\+\+|--)\s*c->v\[|'
                   r'&\s*[A-Za-z_]\w*\s*=\s*c->v\[')
CALL = re.compile(r'\b((?:[A-Za-z_]\w*::)*[A-Za-z_]\w*)\s*(<[^<>()]*>)?\(')
NOT_CALL = frozenset(['if', 'for', 'while', 'switch', 'return', 'sizeof', 'alignof', 'decltype'])
CONTROL = re.compile(r'\bif \(|\belse\b|\bswitch \(|\bfor \(|\bwhile \(|\?')
MIDHOOK = re.compile(r'if \(nx_site_midhook\(c, 0x[0-9a-f]+ULL\)\) return;')
ASSIGN = re.compile(r'\s*=(?!=)')
LANE_WRITE = re.compile(r'\s*(?:[-+*/%&|^]|<<|>>)?=(?!=)')

R, W, M = 'r', 'w', 'm'      # read; whole register written; read and written (a lane, a helper's destination)
# helper -> {argument index: what it does with a register passed by address}; an index not listed: M (headers: ctx.h, neon.h)
_D3 = {0: M, 1: R, 2: R}
_D2 = {0: M, 1: R}
VPTR = {
    'vzero': {0: W}, 'v_dup': {0: W}, 'vget': {0: R}, 'vset': {0: M}, 'wrv': {1: R},
    'v_f3v': _D3, 'v_f3e': _D3, 'v_i3v': _D3, 'v_mull': _D3, 'v_mul_elem': _D3, 'v_bitsel': _D3, 'v_ext': _D3, 'v_perm': _D3,
    'v_f1v': _D2, 'v_frint': _D2, 'v_fred32': _D2, 'v_addv': _D2, 'v_qshrn': _D2, 'v_qshrn_s': _D2, 'v_i1v': _D2,
    'v_xtn': _D2, 'v_shll': _D2, 'v_shift': _D2,
    'v_tbl_p': {0: M, 1: R, 2: R, 3: R, 4: R, 6: R}, 'v_ldn_p': {1: W, 2: W, 3: W, 4: W}, 'v_stn_p': {1: R, 2: R, 3: R, 4: R},
}
# calls that take a register by value or by const reference (cxx.h, cxx_ldst.h)
VALUE_ARGS = frozenset(['aese', 'aesd', 'aesmc', 'aesimc', 'sha1c', 'sha1p', 'sha1m', 'sha1su0', 'sha1su1', 'sha256h',
                        'sha256h2', 'sha256su0', 'sha256su1', 'vst_n', 'vst_lane'])


class VOdd(Exception):
    """A statement form the vector rewrite does not handle: the function's vector registers stay in the Ctx."""


def _close(text, i):
    depth = 0
    for j in range(i, len(text)):
        if text[j] == '(':
            depth += 1
        elif text[j] == ')':
            depth -= 1
            if depth == 0:
                return j + 1
    raise VOdd('unbalanced parentheses')


def _bracket_end(text, i):
    """Index past the ] that closes the [ at text[i]."""
    depth = 0
    for j in range(i, len(text)):
        if text[j] == '[':
            depth += 1
        elif text[j] == ']':
            depth -= 1
            if depth == 0:
                return j + 1
    raise VOdd('unbalanced brackets')


# ---- the helpers that take the Ctx ---------------------------------------------------------------------------------

CTX_HELPER = re.compile(r'\b(v_tbl|v_ldn|v_stn)\(c, ')
INT = re.compile(r'^\d+$')


def _r(n):
    return '&c->v[%d]' % (n & 31)


def canon(text):
    """The statement with v_tbl / v_ldn / v_stn (which index c->v themselves) in their forms that take the registers."""
    if 'v_tbl(c' not in text and 'v_ldn(c' not in text and 'v_stn(c' not in text:
        return text
    out, pos = [], 0
    for m in CTX_HELPER.finditer(text):
        name = m.group(1)
        paren = m.start() + len(name)
        end = _close(text, paren)
        args = _split(text[paren:end])
        if name == 'v_tbl':                       # (c, rd, rn, len, rm, q, tbx)
            if len(args) != 7 or not all(INT.match(a) for a in args[1:]):
                raise VOdd('v_tbl with computed registers')
            rd, rn, ln, rm, q, tbx = (int(a) for a in args[1:])
            tbl = [_r(rn + i) if i < ln else '0' for i in range(4)]
            new = 'v_tbl_p(%s, %s, %d, %s, %d, %d)' % (_r(rd), ', '.join(tbl), ln, _r(rm), q, tbx)
        else:                                     # (c, a, rt, n, sz, q)
            if len(args) != 6 or not all(INT.match(a) for a in args[2:]):
                raise VOdd('%s with computed registers' % name)
            rt, n, sz, q = (int(a) for a in args[2:])
            regs = [_r(rt + k) if k < n else '0' for k in range(4)]
            new = '%s_p(%s, %s, %d, %d, %d)' % (name, args[1], ', '.join(regs), n, sz, q)
        out.append(text[pos:m.start()])
        out.append(new)
        pos = end
    out.append(text[pos:])
    return ''.join(out)


def _split(call):
    """Top-level arguments of '(a, b, ...)'."""
    out, depth, start = [], 0, 1
    for j in range(1, len(call) - 1):
        ch = call[j]
        if ch in '([{':
            depth += 1
        elif ch in ')]}':
            depth -= 1
        elif ch == ',' and depth == 0:
            out.append(call[start:j].strip())
            start = j + 1
    out.append(call[start:len(call) - 1].strip())
    return out


# ---- reads and writes ------------------------------------------------------------------------------------------------

def _calls(text):
    """[(open paren index, end index, name)] of every call in text."""
    out = []
    for m in CALL.finditer(text):
        name = m.group(1).split('::')[-1]
        if name in NOT_CALL:
            continue
        o = m.end() - 1
        out.append((o, _close(text, o), name))
    return out


def _arg(text, calls, p):
    """(name, argument index, call end) of the innermost call whose argument list holds text[p], or None."""
    best = None
    for o, e, name in calls:
        if o < p < e and (best is None or o > best[0]):
            best = (o, e, name)
    if best is None:
        return None
    o, e, name = best
    depth, k = 0, 0
    for ch in text[o + 1:p]:
        if ch in '([{':
            depth += 1
        elif ch in ')]}':
            depth -= 1
        elif ch == ',' and depth == 0:
            k += 1
    return name, k, e


def _under_control(text, p):
    """Whether something before text[p] in the statement may skip it (a mid-function hook's early return does not)."""
    return bool(CONTROL.search(MIDHOOK.sub('', text[:p])))


STRING = re.compile(r'"(?:[^"\\]|\\.)*"')


def events(text, renamed=False):
    """[(pos, kind, N)] of one statement in the order they happen: kind R, W or M (above). A plain write happens at the end
    of its assignment, a helper's whole-register write when the helper returns. renamed: the text names the registers as
    their locals vN (after the rewrite renamed them) instead of c->v[N]."""
    # string literals (a trap's message) blanked out, the positions kept: a register named in one is not a use
    text = STRING.sub(lambda m: '"' + ' ' * (len(m.group(0)) - 2) + '"', text)
    if not renamed and ODD_V.search(text):
        raise VOdd('vector register by address, computed index or reference')
    tok = VLOCAL if renamed else VREG
    calls = None
    ev = []
    for m in tok.finditer(text):
        n, s, e = int(m.group(1)), m.start(), m.end()
        j = s - 1
        while j >= 0 and text[j] == ' ':
            j -= 1
        k = j - 1
        while k >= 0 and text[k] == ' ':
            k -= 1
        if j >= 0 and text[j] == '&' and (k < 0 or text[k] in '(,=;{}?:!~+-*/%<>|^&'):   # a unary &: passed to a helper
            calls = calls if calls is not None else _calls(text)
            a = _arg(text, calls, s)
            if a is None:
                raise VOdd('address of a vector register outside a call')
            name, k, end = a
            mode = VPTR.get(name, {}).get(k, M)
            if mode == W and _under_control(text, s):
                mode = M
            ev.append((end if mode == W else s, mode, n))
            continue
        if e < len(text) and text[e] == '.':                       # a lane
            fm = re.match(r'\.\w+', text[e:])
            k = e + fm.end()
            if k < len(text) and text[k] == '[':
                k = _bracket_end(text, k)
            if LANE_WRITE.match(text, k):
                ev.append((s, M, n))
            else:
                ev.append((s, R, n))
            continue
        a = ASSIGN.match(text, e)
        if a:                                                      # the whole register
            mode = M if _under_control(text, s) else W
            ev.append((assign_end(text, a.end()), mode, n) if mode == W else (s, M, n))
            continue
        calls = calls if calls is not None else _calls(text)
        a = _arg(text, calls, s)
        ev.append((s, M if a is not None and a[0] not in VALUE_ARGS else R, n))
    ev.sort(key=lambda x: (x[0], x[1] != R))
    return ev


@functools.lru_cache(maxsize=1 << 13)
def access(text):
    """(registers whose value on entry the statement may read, registers it may write) of one statement's text (after
    canon()). Raises VOdd for a form it does not know."""
    reads, writes, whole = set(), set(), set()
    for _, kind, n in events(text):
        if kind in (R, M) and n not in whole:
            reads.add(n)
        if kind in (W, M):
            writes.add(n)
        if kind == W:
            whole.add(n)
    return frozenset(reads), frozenset(writes)


# Helpers whose work on a register clang turns into a few whole-vector or single-lane operations once inlined (neon.h,
# ctx.h). The others go over the lanes one by one in a loop (v_tbl_p, v_ext, v_perm, v_shll, v_i3v, ...): a register a
# function only ever hands to those gains nothing in a local, and pays the copy in and out around each call (NxVIo), so it
# stays in the Ctx.
DIRECT_HELPERS = frozenset(['vzero', 'v_dup', 'vget', 'vset', 'wrv', 'v_f3v', 'v_f3e'])


@functools.lru_cache(maxsize=1 << 13)
def direct(text):
    """The registers the statement (after canon()) names other than as an argument of a helper outside DIRECT_HELPERS:
    a lane, a whole-register read or write, a by-value argument, or a DIRECT_HELPERS argument."""
    out, calls = set(), None
    for m in VREG.finditer(text):
        s = m.start()
        j = s - 1
        while j >= 0 and text[j] == ' ':
            j -= 1
        if j >= 0 and text[j] == '&':
            calls = calls if calls is not None else _calls(text)
            a = _arg(text, calls, s)
            if a is not None and a[0] not in DIRECT_HELPERS:
                continue
        out.add(int(m.group(1)))
    return frozenset(out)


# ---- the locals' type ------------------------------------------------------------------------------------------------
#
# A local of the union V128 makes clang split it at every boundary where some statement reads or writes a lane of another
# width (a float lane at 0, a 64-bit half at 8, ...): one register becomes three or four scalars, and every whole-register
# copy or store as many moves. The locals are therefore NxV (locals.h): one host vector, converted to and from V128 where a
# whole register is copied, with lane reads and writes as vector element extract / insert (nx_get / nx_set), and a helper
# that takes a V128 * is handed a temporary copy (NxVIn: read; NxVOut: written whole; NxVIo: read and written) that is
# copied back when the helper returns. A mention this does not turn into one of those is a type error in the C++, never a
# silent difference.
LANES = {'b': 'uint8_t', 'u8': 'uint8_t', 's8': 'int8_t', 'h': 'uint16_t', 'u16': 'uint16_t', 's16': 'int16_t',
         'w': 'uint32_t', 'u32': 'uint32_t', 's32': 'int32_t', 'd': 'uint64_t', 'u64': 'uint64_t', 's64': 'int64_t',
         'f': 'float', 'f32': 'float', 'df': 'double', 'f64': 'double'}
PROXY = {R: 'NxVIn', W: 'NxVOut', M: 'NxVIo'}
COMPOUND = re.compile(r'\s*((?:[-+*/%&|^]|<<|>>)?)=(?!=)')


def typed(text):
    """The statement (after the rewrite named the registers vN) with its vector locals as NxV (above)."""
    return _typed(text, 0, len(text)) if VLOCAL.search(text) else text


def _in_string(text, p):
    return (text.count('"', 0, p) - text.count('\\"', 0, p)) % 2 == 1


def _typed(text, lo, hi):
    out, pos, calls = [], lo, None
    for m in VLOCAL.finditer(text, lo, hi):
        s, e, name = m.start(), m.end(), m.group(0)
        if s < pos or _in_string(text, s):
            continue
        j = s - 1
        while j >= lo and text[j] == ' ':
            j -= 1
        k = j - 1
        while k >= lo and text[k] == ' ':
            k -= 1
        if j >= lo and text[j] == '&' and (k < lo or text[k] in '(,=;{}?:!~+-*/%<>|^&'):   # passed to a helper
            calls = calls if calls is not None else _calls(text)
            a = _arg(text, calls, s)
            if a is None:
                raise VOdd('address of a vector register outside a call')
            mode = VPTR.get(a[0], {}).get(a[1], M)
            if mode == W and _under_control(text, s):
                mode = M
            out.append(text[pos:j])
            out.append('%s(%s)' % (PROXY[mode], name))
            pos = e
        elif e < hi and text[e] == '.':                            # a lane
            fm = re.match(r'\.(\w+)\[', text[e:hi])
            if not fm or fm.group(1) not in LANES:
                raise VOdd('vector lane form %r' % text[e:e + 8])
            t = LANES[fm.group(1)]
            ie = _bracket_end(text, e + fm.end() - 1)
            idx = _typed(text, e + fm.end(), ie - 1)
            out.append(text[pos:s])
            w = COMPOUND.match(text, ie, hi)
            if w:                                                  # written: the old lanes kept
                rs = w.end()
                rend = assign_end(text, rs)
                rhs = _typed(text, rs, rend).strip()
                val = rhs if not w.group(1) else 'nx_get<%s>(%s, %s) %s (%s)' % (t, name, idx, w.group(1), rhs)
                out.append('%s = nx_set<%s>(%s, %s, %s)' % (name, t, name, idx, val))
                pos = rend
            else:
                out.append('nx_get<%s>(%s, %s)' % (t, name, idx))
                pos = ie
    out.append(text[pos:hi])
    return ''.join(out)
