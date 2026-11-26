/* SPDX-License-Identifier: GPL-3.0-or-later
 * Advanced SIMD helpers for lifted code. Included by ctx.h. Adapted from smo-recomp runtime/core/neon.h
 * (GPL-3.0-or-later). Written for correctness first: every helper works element by element. */
#ifndef NXRECOMP_NEON_H
#define NXRECOMP_NEON_H

static inline uint64_t vget(const V128 *v, int sz, int i) {
    switch (sz) {
    case 0: return v->b[i];
    case 1: return v->h[i];
    case 2: return v->w[i];
    default: return v->d[i];
    }
}
static inline void vset(V128 *v, int sz, int i, uint64_t x) {
    switch (sz) {
    case 0: v->b[i] = (uint8_t)x; break;
    case 1: v->h[i] = (uint16_t)x; break;
    case 2: v->w[i] = (uint32_t)x; break;
    default: v->d[i] = x; break;
    }
}
static inline int64_t vsext(uint64_t x, int sz) {
    switch (sz) {
    case 0: return (int8_t)x;
    case 1: return (int16_t)x;
    case 2: return (int32_t)x;
    default: return (int64_t)x;
    }
}

/* AArch64 FMAX/FMIN propagate NaN; the NM variants return the number: exact versions in fpexact.h (fp_maxmin32 / 64). */

enum { F_ADD, F_SUB, F_MUL, F_DIV, F_MLA, F_MLS, F_MAX, F_MIN, F_MAXNM, F_MINNM, F_ABD,
       F_CMEQ, F_CMGE, F_CMGT, F_RECPS, F_RSQRTS, F_ADDP };

static inline float f3s(int op, float acc, float a, float b, uint32_t *mask, int *is_mask) {
    switch (op) {
    case F_ADD: return fp_add32(a, b);
    case F_SUB: return fp_sub32(a, b);
    case F_MUL: return fp_mul32(a, b);
    case F_DIV: return fp_div32(a, b);
    case F_MLA: return fp_fma32(a, b, acc);
    case F_MLS: return fp_fma32(fp_neg32(a), b, acc);
    case F_MAX: return fp_maxmin32(a, b, 0, 0);
    case F_MIN: return fp_maxmin32(a, b, 1, 0);
    case F_MAXNM: return fp_maxmin32(a, b, 0, 1);
    case F_MINNM: return fp_maxmin32(a, b, 1, 1);
    case F_ABD: return fp_abs32(fp_sub32(a, b));
    case F_RECPS: return fp_recps32(a, b);
    case F_RSQRTS: return fp_rsqrts32(a, b);
    case F_CMEQ: *is_mask = 1; *mask = a == b ? ~0u : 0; return 0;
    case F_CMGE: *is_mask = 1; *mask = a >= b ? ~0u : 0; return 0;
    case F_CMGT: *is_mask = 1; *mask = a > b ? ~0u : 0; return 0;
    }
    return 0;
}
static inline double f3d(int op, double acc, double a, double b, uint64_t *mask, int *is_mask) {
    switch (op) {
    case F_ADD: return fp_add64(a, b);
    case F_SUB: return fp_sub64(a, b);
    case F_MUL: return fp_mul64(a, b);
    case F_DIV: return fp_div64(a, b);
    case F_MLA: return fp_fma64(a, b, acc);
    case F_MLS: return fp_fma64(fp_neg64(a), b, acc);
    case F_MAX: return fp_maxmin64(a, b, 0, 0);
    case F_MIN: return fp_maxmin64(a, b, 1, 0);
    case F_MAXNM: return fp_maxmin64(a, b, 0, 1);
    case F_MINNM: return fp_maxmin64(a, b, 1, 1);
    case F_ABD: return fp_abs64(fp_sub64(a, b));
    case F_RECPS: return fp_recps64(a, b);
    case F_RSQRTS: return fp_rsqrts64(a, b);
    case F_CMEQ: *is_mask = 1; *mask = a == b ? ~0ull : 0; return 0;
    case F_CMGE: *is_mask = 1; *mask = a >= b ? ~0ull : 0; return 0;
    case F_CMGT: *is_mask = 1; *mask = a > b ? ~0ull : 0; return 0;
    }
    return 0;
}

/* Floating-point "three same": n elements, upper part of the destination cleared. The exact path: every op, lane by lane. */
static inline void v_f3v_exact(V128 *d, const V128 *pn, const V128 *pm, int op, int dbl, int n) {
    V128 a = *pn, b = *pm, acc = *d, r;
    r.d[0] = 0; r.d[1] = 0;
    if (op == F_ADDP) {
        if (dbl) { r.df[0] = fp_add64(a.df[0], a.df[1]); if (n == 2) r.df[1] = fp_add64(b.df[0], b.df[1]); }
        else {
            for (int i = 0; i < n / 2; i++) r.f[i] = fp_add32(a.f[2 * i], a.f[2 * i + 1]);
            for (int i = 0; i < n / 2; i++) r.f[n / 2 + i] = fp_add32(b.f[2 * i], b.f[2 * i + 1]);
        }
        *d = r;
        return;
    }
    for (int i = 0; i < n; i++) {
        int is_mask = 0;
        if (dbl) {
            uint64_t m = 0;
            double v = f3d(op, acc.df[i], a.df[i], b.df[i], &m, &is_mask);
            if (is_mask) r.d[i] = m; else r.df[i] = v;      /* every arithmetic result is already exact (fpexact.h) */
        } else {
            uint32_t m = 0;
            float v = f3s(op, acc.f[i], a.f[i], b.f[i], &m, &is_mask);
            if (is_mask) r.w[i] = m; else r.f[i] = v;
        }
    }
    *d = r;
}
/* Same, with the second operand taken from one element of vm. */
static inline void v_f3e_exact(V128 *d, const V128 *pn, const V128 *pm, int idx, int op, int dbl, int n) {
    V128 b;
    for (int i = 0; i < 4; i++) { if (dbl) b.df[i & 1] = pm->df[idx]; else b.f[i] = pm->f[idx]; }
    v_f3v_exact(d, pn, &b, op, dbl, n);
}

/* v_f3v / v_f3e: the whole operation as one host vector operation (clang vector extensions, any host), and the exact path above out
 * of line only when an active lane is NaN, the one case where the two can differ: add, subtract, multiply, divide and fused
 * multiply-add give the IEEE result on every host, which is what fp_add32 & co. return whenever it is not NaN, and the result is
 * NaN whenever an operand is, so a result without NaN is exact. MAX / MIN (and the NM forms) are a compare and select with +0 > -0,
 * checked on the operands (a select can drop a NaN). The compares are exact as they are. The fused ops (MLA, MLS, RECPS, RSQRTS)
 * only where the fused step is one host instruction (x86-64 built for FMA, AArch64); elsewhere fmaf is a library call and the exact
 * lane loop stays, as it does for the one-lane FADDP. RECPS / RSQRTS: their inf * 0 cases give NaN in the fused step, and RSQRTS
 * takes the exact path for an operand a below 2 * FLT_MIN (fp_rsqrts32's other forms). Why: clang -O1 does not unroll the exact
 * path's lane loop, so every op went through a stack temporary lane by lane (a game's culling loop: ~107 -> ~34 Zen 2 cycles per
 * pass by llvm-mca), and the NaN rules stay out of line so they do not make every use big (as fp_fma32_nan in fpexact.h). */
#if defined(__clang__) && defined(__has_builtin)
#define NX_VFAST 1
#if __has_builtin(__builtin_elementwise_fma) && (defined(__FMA__) || defined(__aarch64__))
#define NX_VFAST_FMA 1
#endif
#endif

#ifdef NX_VFAST
/* Any lane of a mask set: one movmsk / umaxv with the reduce builtin, else an OR of the lanes. */
#if __has_builtin(__builtin_reduce_or)
#define NX_VANY(m) (__builtin_reduce_or(m) != 0)
#else
#define NX_VANY(m) ((sizeof(m) == 16 && sizeof((m)[0]) == 4) ? ((m)[0] | (m)[1] | (m)[2] | (m)[3]) != 0 : ((m)[0] | (m)[1]) != 0)
#endif
typedef float nx_vf4 __attribute__((vector_size(16)));
typedef double nx_vd2 __attribute__((vector_size(16)));
typedef int nx_vi4 __attribute__((vector_size(16)));
typedef long long nx_vl2 __attribute__((vector_size(16)));

/* The operands by value: a caller's registers kept in locals (nxrecomp/locals.py) do not have their address taken by an out of
 * line call, which would keep them in memory in the whole function. */
static __attribute__((noinline, cold)) V128 v_f3v_nan(V128 d, V128 a, V128 b, int op, int dbl, int n) {
    v_f3v_exact(&d, &a, &b, op, dbl, n);
    return d;
}
static __attribute__((noinline, cold)) V128 v_f3e_nan(V128 d, V128 a, V128 b, int idx, int op, int dbl, int n) {
    v_f3e_exact(&d, &a, &b, idx, op, dbl, n);
    return d;
}

/* One op on the lanes. Returns 1 with the result in *out (lanes from n up cleared), 2 when an active lane is NaN (the exact path
 * decides), 0 for an op without a fast form. acc is the destination's old value (MLA / MLS). */
static inline __attribute__((always_inline)) int v_fast32(nx_vi4 *out, nx_vf4 a, nx_vf4 b, nx_vf4 acc, int op, int n) {
    const nx_vi4 lm = n == 4 ? (nx_vi4){-1, -1, -1, -1} : n == 2 ? (nx_vi4){-1, -1, 0, 0} : (nx_vi4){-1, 0, 0, 0};
    nx_vf4 r;
    nx_vi4 bad;
    (void)acc;
    if (n != 4) {   /* inactive lanes may hold anything (integers, denormals): zeroed, the op takes no slow assist on them */
        a = (nx_vf4)((nx_vi4)a & lm);
        b = (nx_vf4)((nx_vi4)b & lm);
        acc = (nx_vf4)((nx_vi4)acc & lm);
    }
    switch (op) {
    case F_ADD: r = a + b; break;
    case F_SUB: r = a - b; break;
    case F_MUL: r = a * b; break;
    case F_DIV: r = a / b; break;
#ifdef NX_VFAST_FMA
    case F_MLA: r = __builtin_elementwise_fma(a, b, acc); break;
    case F_MLS: r = __builtin_elementwise_fma(-a, b, acc); break;
    case F_RECPS: r = __builtin_elementwise_fma(-a, b, (nx_vf4){2.0f, 2.0f, 2.0f, 2.0f}); break;   /* inf * 0 gives NaN here */
    case F_RSQRTS: {   /* fp_rsqrts32's common case, |a| >= 2 * FLT_MIN: fma(-a * 0.5, b, 1.5); the others take the exact path */
        const nx_vf4 tiny = {2.0f * 1.17549435e-38f, 2.0f * 1.17549435e-38f, 2.0f * 1.17549435e-38f, 2.0f * 1.17549435e-38f};
        bad = ~((nx_vf4)((nx_vi4)a & 0x7fffffff) >= tiny) & lm;
        if (NX_VANY(bad)) return 2;
        r = __builtin_elementwise_fma(-a * 0.5f, b, (nx_vf4){1.5f, 1.5f, 1.5f, 1.5f});
        break;
    }
#endif
    case F_ABD: r = a - b; break;
    case F_ADDP:
        if (n == 1) return 0;
        r = n == 4 ? __builtin_shufflevector(a, b, 0, 2, 4, 6) + __builtin_shufflevector(a, b, 1, 3, 5, 7)
                   : __builtin_shufflevector(a, b, 0, 4, 2, 6) + __builtin_shufflevector(a, b, 1, 5, 3, 7);
        break;
    case F_CMEQ: *out = (a == b) & lm; return 1;
    case F_CMGE: *out = (a >= b) & lm; return 1;
    case F_CMGT: *out = (a > b) & lm; return 1;
    case F_MAX: case F_MIN: case F_MAXNM: case F_MINNM: {
        bad = ((a != a) | (b != b)) & lm;
        if (NX_VANY(bad)) return 2;
        const nx_vi4 A = (nx_vi4)a, B = (nx_vi4)b, gt = a > b, lt = a < b, eq = ~(gt | lt);
        const int mn = op == F_MIN || op == F_MINNM;
        *out = (((mn ? lt : gt) & A) | ((mn ? gt : lt) & B) | (eq & (mn ? (A | B) : (A & B)))) & lm;
        return 1;
    }
    default: return 0;
    }
    bad = (r != r) & lm;
    if (NX_VANY(bad)) return 2;
    *out = (nx_vi4)r & lm;
    if (op == F_ABD) *out &= (nx_vi4){0x7fffffff, 0x7fffffff, 0x7fffffff, 0x7fffffff};
    return 1;
}
static inline __attribute__((always_inline)) int v_fast64(nx_vl2 *out, nx_vd2 a, nx_vd2 b, nx_vd2 acc, int op, int n) {
    const nx_vl2 lm = n == 2 ? (nx_vl2){-1, -1} : (nx_vl2){-1, 0};
    nx_vd2 r;
    nx_vl2 bad;
    (void)acc;
    if (n != 2 && op != F_ADDP) {   /* the inactive lane zeroed, as in v_fast32 (not FADDP: its pair is lanes 0 and 1) */
        a = (nx_vd2)((nx_vl2)a & lm);
        b = (nx_vd2)((nx_vl2)b & lm);
        acc = (nx_vd2)((nx_vl2)acc & lm);
    }
    switch (op) {
    case F_ADD: r = a + b; break;
    case F_SUB: r = a - b; break;
    case F_MUL: r = a * b; break;
    case F_DIV: r = a / b; break;
#ifdef NX_VFAST_FMA
    case F_MLA: r = __builtin_elementwise_fma(a, b, acc); break;
    case F_MLS: r = __builtin_elementwise_fma(-a, b, acc); break;
    case F_RECPS: r = __builtin_elementwise_fma(-a, b, (nx_vd2){2.0, 2.0}); break;
    case F_RSQRTS: {
        const nx_vd2 tiny = {2.0 * 2.2250738585072014e-308, 2.0 * 2.2250738585072014e-308};
        bad = ~((nx_vd2)((nx_vl2)a & 0x7fffffffffffffffll) >= tiny) & lm;
        if (NX_VANY(bad)) return 2;
        r = __builtin_elementwise_fma(-a * 0.5, b, (nx_vd2){1.5, 1.5});
        break;
    }
#endif
    case F_ABD: r = a - b; break;
    case F_ADDP: r = __builtin_shufflevector(a, b, 0, 2) + __builtin_shufflevector(a, b, 1, 3); break;
    case F_CMEQ: *out = (a == b) & lm; return 1;
    case F_CMGE: *out = (a >= b) & lm; return 1;
    case F_CMGT: *out = (a > b) & lm; return 1;
    case F_MAX: case F_MIN: case F_MAXNM: case F_MINNM: {
        bad = ((a != a) | (b != b)) & lm;
        if (NX_VANY(bad)) return 2;
        const nx_vl2 A = (nx_vl2)a, B = (nx_vl2)b, gt = a > b, lt = a < b, eq = ~(gt | lt);
        const int mn = op == F_MIN || op == F_MINNM;
        *out = (((mn ? lt : gt) & A) | ((mn ? gt : lt) & B) | (eq & (mn ? (A | B) : (A & B)))) & lm;
        return 1;
    }
    default: return 0;
    }
    bad = (r != r) & lm;
    if (NX_VANY(bad)) return 2;
    *out = (nx_vl2)r & lm;
    if (op == F_ABD) *out &= (nx_vl2){0x7fffffffffffffffll, 0x7fffffffffffffffll};
    return 1;
}
/* The operands as vectors (memcpy: a V128 in memory is one 16-byte load), the result into *d only on the fast path, so the
 * exact path still sees the old *d, *pn and *pm when the destination is also an operand. */
static inline __attribute__((always_inline)) int v_fast(V128 *d, const V128 *pn, nx_vf4 bf, nx_vd2 bd, int op, int dbl, int n) {
    int k;
    if (dbl) {
        nx_vd2 a, acc; nx_vl2 r;
        memcpy(&a, pn, 16); memcpy(&acc, d, 16);
        k = v_fast64(&r, a, bd, acc, op, n);
        if (k == 1) memcpy(d, &r, 16);
    } else {
        nx_vf4 a, acc; nx_vi4 r;
        memcpy(&a, pn, 16); memcpy(&acc, d, 16);
        k = v_fast32(&r, a, bf, acc, op, n);
        if (k == 1) memcpy(d, &r, 16);
    }
    return k;
}
static inline __attribute__((always_inline)) void v_f3v(V128 *d, const V128 *pn, const V128 *pm, int op, int dbl, int n) {
    nx_vf4 bf; nx_vd2 bd;
    memcpy(&bf, pm, 16); memcpy(&bd, pm, 16);
    int k = v_fast(d, pn, bf, bd, op, dbl, n);
    if (k == 2) *d = v_f3v_nan(*d, *pn, *pm, op, dbl, n);
    else if (k == 0) v_f3v_exact(d, pn, pm, op, dbl, n);
}
static inline __attribute__((always_inline)) void v_f3e(V128 *d, const V128 *pn, const V128 *pm, int idx, int op, int dbl, int n) {
    nx_vf4 bf = {0, 0, 0, 0}; nx_vd2 bd = {0, 0};
    if (dbl) { double x = pm->df[idx]; bd = (nx_vd2){x, x}; }
    else { float x = pm->f[idx]; bf = (nx_vf4){x, x, x, x}; }
    int k = v_fast(d, pn, bf, bd, op, dbl, n);
    if (k == 2) *d = v_f3e_nan(*d, *pn, *pm, idx, op, dbl, n);
    else if (k == 0) v_f3e_exact(d, pn, pm, idx, op, dbl, n);
}
#else
static inline void v_f3v(V128 *d, const V128 *pn, const V128 *pm, int op, int dbl, int n) { v_f3v_exact(d, pn, pm, op, dbl, n); }
static inline void v_f3e(V128 *d, const V128 *pn, const V128 *pm, int idx, int op, int dbl, int n) {
    v_f3e_exact(d, pn, pm, idx, op, dbl, n);
}
#endif

enum { F1_ABS, F1_NEG, F1_SQRT, F1_RSQRTE, F1_RECPE, F1_SCVTF, F1_UCVTF, F1_CVTZS, F1_CVTZU,
       F1_CMEQ0, F1_CMGT0, F1_CMGE0, F1_CMLT0, F1_CMLE0 };

static inline void v_f1v(V128 *d, const V128 *pn, int op, int dbl, int n) {
    V128 a = *pn, r;
    r.d[0] = 0; r.d[1] = 0;
    for (int i = 0; i < n; i++) {
        if (dbl) {
            double x = a.df[i];
            switch (op) {
            case F1_ABS: r.df[i] = fp_abs64(x); break;
            case F1_NEG: r.df[i] = fp_neg64(x); break;
            case F1_SQRT: r.df[i] = fp_sqrt64(x); break;
            case F1_RSQRTE: r.df[i] = rsqrte_d(x); break;
            case F1_RECPE: r.df[i] = recpe_d(x); break;
            case F1_SCVTF: r.df[i] = (double)(int64_t)a.d[i]; break;
            case F1_UCVTF: r.df[i] = (double)a.d[i]; break;
            case F1_CVTZS: r.d[i] = f2s64(trunc(x)); break;
            case F1_CVTZU: r.d[i] = f2u64(trunc(x)); break;
            case F1_CMEQ0: r.d[i] = x == 0 ? ~0ull : 0; break;
            case F1_CMGT0: r.d[i] = x > 0 ? ~0ull : 0; break;
            case F1_CMGE0: r.d[i] = x >= 0 ? ~0ull : 0; break;
            case F1_CMLT0: r.d[i] = x < 0 ? ~0ull : 0; break;
            case F1_CMLE0: r.d[i] = x <= 0 ? ~0ull : 0; break;
            }
        } else {
            float x = a.f[i];
            switch (op) {
            case F1_ABS: r.f[i] = fp_abs32(x); break;
            case F1_NEG: r.f[i] = fp_neg32(x); break;
            case F1_SQRT: r.f[i] = fp_sqrt32(x); break;
            case F1_RSQRTE: r.f[i] = rsqrte_f(x); break;
            case F1_RECPE: r.f[i] = recpe_f(x); break;
            case F1_SCVTF: r.f[i] = (float)(int32_t)a.w[i]; break;
            case F1_UCVTF: r.f[i] = (float)a.w[i]; break;
            case F1_CVTZS: r.w[i] = f2s32(trunc((double)x)); break;
            case F1_CVTZU: r.w[i] = f2u32(trunc((double)x)); break;
            case F1_CMEQ0: r.w[i] = x == 0 ? ~0u : 0; break;
            case F1_CMGT0: r.w[i] = x > 0 ? ~0u : 0; break;
            case F1_CMGE0: r.w[i] = x >= 0 ? ~0u : 0; break;
            case F1_CMLT0: r.w[i] = x < 0 ? ~0u : 0; break;
            case F1_CMLE0: r.w[i] = x <= 0 ? ~0u : 0; break;
            }
        }
    }
    *d = r;
}

/* FRINTA / FRINTM / FRINTP / FRINTZ / FRINTN / FRINTX / FRINTI on n elements; modes as in fp_frint32 (fpexact.h). */
static inline void v_frint(V128 *d, const V128 *pn, int mode, int dbl, int n) {
    V128 a = *pn, r;
    r.d[0] = 0; r.d[1] = 0;
    for (int i = 0; i < n; i++) {
        if (dbl) r.df[i] = fp_frint64(a.df[i], mode);
        else r.f[i] = fp_frint32(a.f[i], mode);
    }
    *d = r;
}

/* FMAXV / FMINV / FMAXNMV / FMINNMV across the four single lanes. Arm's Reduce is a tree, (lane0 op lane1) op
 * (lane2 op lane3), with the operand order of fpexact.h. The result goes to element 0; the rest is cleared. */
static inline void v_fred32(V128 *d, const V128 *pn, int is_min, int num) {
    uint32_t lo = fp_maxmin32_bits(pn->w[0], pn->w[1], is_min, num);
    uint32_t hi = fp_maxmin32_bits(pn->w[2], pn->w[3], is_min, num);
    uint32_t r = fp_maxmin32_bits(lo, hi, is_min, num);
    d->d[0] = 0; d->d[1] = 0;
    d->w[0] = r;
}

enum { I_ADD, I_SUB, I_MUL, I_CMEQ, I_CMGT, I_CMHI, I_CMGE, I_CMHS, I_CMTST, I_SQADD, I_UQADD, I_SQSUB, I_UQSUB, I_MLA };

/* saturation of an exact result to a signed / unsigned element of size sz (FPSR.QC is not modelled; the lifter
 * reads FPSR as 0) */
static inline uint64_t v_sat_s(__int128 v, int sz) {
    __int128 hi = sz == 3 ? (__int128)INT64_MAX : (((__int128)1 << ((8 << sz) - 1)) - 1), lo = -hi - 1;
    if (v > hi) v = hi;
    if (v < lo) v = lo;
    return (uint64_t)v & (sz == 3 ? ~0ull : ((1ull << (8 << sz)) - 1));
}
static inline uint64_t v_sat_u(__int128 v, int sz) {
    __int128 hi = sz == 3 ? (__int128)UINT64_MAX : (((__int128)1 << (8 << sz)) - 1);
    if (v > hi) v = hi;
    if (v < 0) v = 0;
    return (uint64_t)v;
}

static inline void v_i3v(V128 *d, const V128 *pn, const V128 *pm, int op, int sz, int n) {
    V128 a = *pn, b = *pm, acc = *d, r;
    r.d[0] = 0; r.d[1] = 0;
    uint64_t ones = sz == 3 ? ~0ull : ((1ull << (8 << sz)) - 1);
    for (int i = 0; i < n; i++) {
        uint64_t x = vget(&a, sz, i), y = vget(&b, sz, i), z = 0;
        switch (op) {
        case I_ADD: z = x + y; break;
        case I_SUB: z = x - y; break;
        case I_MUL: z = x * y; break;
        case I_CMEQ: z = x == y ? ones : 0; break;
        case I_CMGT: z = vsext(x, sz) > vsext(y, sz) ? ones : 0; break;
        case I_CMGE: z = vsext(x, sz) >= vsext(y, sz) ? ones : 0; break;
        case I_CMHI: z = x > y ? ones : 0; break;
        case I_CMHS: z = x >= y ? ones : 0; break;
        case I_CMTST: z = (x & y) ? ones : 0; break;
        case I_SQADD: z = v_sat_s((__int128)vsext(x, sz) + vsext(y, sz), sz); break;
        case I_UQADD: z = v_sat_u((__int128)x + y, sz); break;
        case I_SQSUB: z = v_sat_s((__int128)vsext(x, sz) - vsext(y, sz), sz); break;
        case I_UQSUB: z = v_sat_u((__int128)x - y, sz); break;
        case I_MLA: z = vget(&acc, sz, i) + x * y; break;            /* d += n * m, modulo the size */
        }
        vset(&r, sz, i, z);
    }
    *d = r;
}

/* ADDV: the sum of the n elements (size sz) of n, modulo the size, alone in d (the rest zeroed). */
static inline void v_addv(V128 *d, const V128 *pn, int sz, int n) {
    uint64_t s = 0;
    for (int i = 0; i < n; i++) s += vget(pn, sz, i);
    V128 r;
    r.d[0] = 0; r.d[1] = 0;
    vset(&r, sz, 0, s);
    *d = r;
}

/* SMULL/UMULL, SMLAL/UMLAL, SMLSL/UMLSL (vector and by element). Source elements of size sz from the lower
 * (upper = 0) or upper (SMULL2 ..., upper = 1) half of n and m; results of size sz + 1 fill d. acc: 0 = d := product,
 * 1 = d += product, 2 = d -= product (modulo the result size, as the instructions do). elem >= 0: every product uses
 * element `elem` of m (the indexed form; m is then read whole, not its upper half). */
static inline void v_mull(V128 *d, const V128 *pn, const V128 *pm, int sz, int upper, int is_unsigned, int acc, int elem) {
    V128 a = *pn, b = *pm, r = *d;
    int n = 8 >> sz, base = upper ? n : 0, rs = sz + 1;
    for (int i = 0; i < n; i++) {
        uint64_t x = vget(&a, sz, base + i), y = vget(&b, sz, elem >= 0 ? elem : base + i);
        uint64_t p = is_unsigned ? x * y : (uint64_t)(vsext(x, sz) * vsext(y, sz));
        uint64_t old = acc ? vget(&r, rs, i) : 0;
        uint64_t z = acc == 1 ? old + p : acc == 2 ? old - p : p;
        vset(&r, rs, i, z);
    }
    if (!acc) { V128 t; t.d[0] = 0; t.d[1] = 0; for (int i = 0; i < n; i++) vset(&t, rs, i, vget(&r, rs, i)); r = t; }
    *d = r;
}

/* MUL / MLA / MLS (vector, by element): every element of n times element `elem` of m, modulo the size. */
static inline void v_mul_elem(V128 *d, const V128 *pn, const V128 *pm, int sz, int elem, int acc, int n) {
    V128 a = *pn, r = *d, out;
    uint64_t y = vget(pm, sz, elem);
    out.d[0] = 0; out.d[1] = 0;
    for (int i = 0; i < n; i++) {
        uint64_t p = vget(&a, sz, i) * y, old = vget(&r, sz, i);
        vset(&out, sz, i, acc == 1 ? old + p : acc == 2 ? old - p : p);
    }
    *d = out;
}

/* saturating narrowing shift right: SQSHRN / SQRSHRN (signed -> signed), UQSHRN / UQRSHRN (unsigned ->
 * unsigned), SQSHRUN / SQRSHRUN (signed -> unsigned). Elements of size dsz + 1 of n are shifted right by `shift`
 * (with rounding: + 1 << (shift - 1) first), saturated to size dsz, and written to the lower half of d (upper half
 * zeroed) or, for the "2" forms (upper = 1), to the upper half (lower half kept). */
static inline void v_qshrn(V128 *d, const V128 *pn, int shift, int dsz, int round, int src_signed, int dst_signed, int upper) {
    V128 a = *pn, r = *d;
    int n = 8 >> dsz, ssz = dsz + 1;
    uint64_t out[16];
    for (int i = 0; i < n; i++) {
        uint64_t x = vget(&a, ssz, i);
        __int128 v = src_signed ? (__int128)vsext(x, ssz) : (__int128)x;
        if (round) v += (__int128)1 << (shift - 1);
        v >>= shift;
        out[i] = dst_signed ? v_sat_s(v, dsz) : v_sat_u(v, dsz);
    }
    if (!upper) { r.d[0] = 0; r.d[1] = 0; }
    for (int i = 0; i < n; i++) vset(&r, dsz, (upper ? n : 0) + i, out[i]);
    *d = r;
}
/* the scalar forms of the same (SQRSHRN h, s, #n ...): element 0 only, the rest of d zeroed. */
static inline void v_qshrn_s(V128 *d, const V128 *pn, int shift, int dsz, int round, int src_signed, int dst_signed) {
    uint64_t x = vget(pn, dsz + 1, 0);
    __int128 v = src_signed ? (__int128)vsext(x, dsz + 1) : (__int128)x;
    if (round) v += (__int128)1 << (shift - 1);
    v >>= shift;
    V128 r;
    r.d[0] = 0; r.d[1] = 0;
    vset(&r, dsz, 0, dst_signed ? v_sat_s(v, dsz) : v_sat_u(v, dsz));
    *d = r;
}

enum { I1_NOT, I1_NEG, I1_ABS, I1_CMEQ0, I1_REV64, I1_CNT };

static inline void v_i1v(V128 *d, const V128 *pn, int op, int sz, int n) {
    V128 a = *pn, r;
    r.d[0] = 0; r.d[1] = 0;
    uint64_t ones = sz == 3 ? ~0ull : ((1ull << (8 << sz)) - 1);
    int per64 = 8 >> sz;
    for (int i = 0; i < n; i++) {
        uint64_t x = vget(&a, sz, i), z = 0;
        switch (op) {
        case I1_NOT: z = ~x; break;
        case I1_NEG: z = 0 - x; break;
        case I1_ABS: z = vsext(x, sz) < 0 ? 0 - x : x; break;
        case I1_CMEQ0: z = x == 0 ? ones : 0; break;
        case I1_CNT: z = (uint64_t)__builtin_popcountll(x); break;
        case I1_REV64: vset(&r, sz, (i / per64) * per64 + (per64 - 1 - i % per64), x); continue;
        }
        vset(&r, sz, i, z);
    }
    *d = r;
}

/* Narrow each element of vn to half size: XTN writes the low half of the destination and zeroes the upper half; XTN2
 * (upper = 1) writes the upper half and keeps the lower. */
static inline void v_xtn(V128 *d, const V128 *pn, int sz, int upper) {
    V128 a = *pn, r;
    if (upper) r = *d; else { r.d[0] = 0; r.d[1] = 0; }
    for (int i = 0; i < (8 >> sz); i++) vset(&r, sz, (upper ? (8 >> sz) : 0) + i, vget(&a, sz + 1, i));
    *d = r;
}

/* BSL / BIT / BIF */
static inline void v_bitsel(V128 *d, const V128 *pn, const V128 *pm, int kind, int q) {
    V128 r;
    for (int i = 0; i < 2; i++) {
        uint64_t x = d->d[i], n = pn->d[i], m = pm->d[i];
        r.d[i] = kind == 1 ? (x & n) | (~x & m)              /* bsl: mask in destination */
               : kind == 2 ? (x & ~m) | (n & m)              /* bit: insert if true      */
               :             (x & m) | (n & ~m);             /* bif: insert if false     */
    }
    if (!q) r.d[1] = 0;
    *d = r;
}

static inline void v_dup(V128 *d, uint64_t value, int sz, int n) {
    V128 r;
    r.d[0] = 0; r.d[1] = 0;
    for (int i = 0; i < n; i++) vset(&r, sz, i, value);
    *d = r;
}

static inline void v_ext(V128 *d, const V128 *pn, const V128 *pm, int imm, int q) {
    V128 a = *pn, b = *pm, r;
    int n = q ? 16 : 8;
    r.d[0] = 0; r.d[1] = 0;
    for (int i = 0; i < n; i++) r.b[i] = (imm + i < n) ? a.b[imm + i] : b.b[imm + i - n];
    *d = r;
}

/* TBL / TBX with `len` consecutive table registers starting at index rn. */
static inline void v_tbl(Ctx *c, int rd, int rn, int len, int rm, int q, int tbx) {
    uint8_t table[64];
    for (int i = 0; i < len; i++) memcpy(table + 16 * i, c->v[(rn + i) & 31].b, 16);
    V128 idx = c->v[rm], r = c->v[rd];
    int n = q ? 16 : 8;
    for (int i = 0; i < n; i++) {
        if (idx.b[i] < 16 * len) r.b[i] = table[idx.b[i]];
        else if (!tbx) r.b[i] = 0;
    }
    if (!q) r.d[1] = 0;
    c->v[rd] = r;
}

/* LDn / STn multiple structures (n = 2..4): elements are interleaved in memory,
 * element i of register k lives at memory element (i * n + k). */
static inline void v_ldn(Ctx *c, uint64_t a, int rt, int n, int sz, int q) {
    int count = (q ? 16 : 8) >> sz, es = 1 << sz;
    V128 r[4];
    for (int k = 0; k < n; k++) { r[k].d[0] = 0; r[k].d[1] = 0; }
    for (int i = 0; i < count; i++)
        for (int k = 0; k < n; k++) {
            uint64_t v = 0;
            memcpy(&v, (void *)(uintptr_t)(a + (uint64_t)((i * n + k) * es)), (size_t)es);
            vset(&r[k], sz, i, v);
        }
    for (int k = 0; k < n; k++) c->v[(rt + k) & 31] = r[k];
}
static inline void v_stn(Ctx *c, uint64_t a, int rt, int n, int sz, int q) {
    int count = (q ? 16 : 8) >> sz, es = 1 << sz;
    for (int i = 0; i < count; i++)
        for (int k = 0; k < n; k++) {
            uint64_t v = vget(&c->v[(rt + k) & 31], sz, i);
            memcpy((void *)(uintptr_t)(a + (uint64_t)((i * n + k) * es)), &v, (size_t)es);
        }
}

/* v_tbl, v_ldn and v_stn on registers kept in locals of the lifted function (nxrecomp/locals.py with vec_locals): the same
 * results, with the registers passed by address instead of indexed in the Ctx (t0..t3, d0..d3, s0..s3: the len / n
 * consecutive registers; the unused ones are null). TBL / TBX read every operand before writing *d, as v_tbl does. */
static inline void v_tbl_p(V128 *d, const V128 *t0, const V128 *t1, const V128 *t2, const V128 *t3, int len, const V128 *pm,
                           int q, int tbx) {
    uint8_t table[64];
    const V128 *t[4] = {t0, t1, t2, t3};
    for (int i = 0; i < len; i++) memcpy(table + 16 * i, t[i]->b, 16);
    V128 idx = *pm, r = *d;
    int n = q ? 16 : 8;
    for (int i = 0; i < n; i++) {
        if (idx.b[i] < 16 * len) r.b[i] = table[idx.b[i]];
        else if (!tbx) r.b[i] = 0;
    }
    if (!q) r.d[1] = 0;
    *d = r;
}
static inline void v_ldn_p(uint64_t a, V128 *d0, V128 *d1, V128 *d2, V128 *d3, int n, int sz, int q) {
    int count = (q ? 16 : 8) >> sz, es = 1 << sz;
    V128 *d[4] = {d0, d1, d2, d3};
    V128 r[4];
    for (int k = 0; k < n; k++) { r[k].d[0] = 0; r[k].d[1] = 0; }
    for (int i = 0; i < count; i++)
        for (int k = 0; k < n; k++) {
            uint64_t v = 0;
            memcpy(&v, (void *)(uintptr_t)(a + (uint64_t)((i * n + k) * es)), (size_t)es);
            vset(&r[k], sz, i, v);
        }
    for (int k = 0; k < n; k++) *d[k] = r[k];
}
static inline void v_stn_p(uint64_t a, const V128 *s0, const V128 *s1, const V128 *s2, const V128 *s3, int n, int sz, int q) {
    int count = (q ? 16 : 8) >> sz, es = 1 << sz;
    const V128 *s[4] = {s0, s1, s2, s3};
    for (int i = 0; i < count; i++)
        for (int k = 0; k < n; k++) {
            uint64_t v = vget(s[k], sz, i);
            memcpy((void *)(uintptr_t)(a + (uint64_t)((i * n + k) * es)), &v, (size_t)es);
        }
}

/* UZP1/TRN1/ZIP1/UZP2/TRN2/ZIP2: opcode is bits 14:12 of the instruction. */
static inline void v_perm(V128 *d, const V128 *pn, const V128 *pm, int opcode, int sz, int n) {
    V128 a = *pn, b = *pm, r;
    int part = (opcode >> 2) & 1, kind = opcode & 3, half = n / 2;
    r.d[0] = 0; r.d[1] = 0;
    for (int i = 0; i < half; i++) {
        uint64_t lo, hi;
        if (kind == 1) {                                     /* uzp */
            lo = vget(&a, sz, 2 * i + part);
            hi = vget(&b, sz, 2 * i + part);
            vset(&r, sz, i, lo);
            vset(&r, sz, half + i, hi);
        } else if (kind == 2) {                              /* trn */
            vset(&r, sz, 2 * i, vget(&a, sz, 2 * i + part));
            vset(&r, sz, 2 * i + 1, vget(&b, sz, 2 * i + part));
        } else {                                             /* zip */
            vset(&r, sz, 2 * i, vget(&a, sz, part * half + i));
            vset(&r, sz, 2 * i + 1, vget(&b, sz, part * half + i));
        }
    }
    *d = r;
}

/* SSHLL/USHLL (also SXTL/UXTL): widen the low (or high) half and shift left. */
static inline void v_shll(V128 *d, const V128 *pn, int shift, int sz, int is_unsigned, int upper) {
    V128 a = *pn, r;
    int n = 8 >> sz;
    r.d[0] = 0; r.d[1] = 0;
    for (int i = 0; i < n; i++) {
        uint64_t x = vget(&a, sz, i + (upper ? n : 0));
        vset(&r, sz + 1, i, (is_unsigned ? x : (uint64_t)vsext(x, sz)) << shift);
    }
    *d = r;
}
/* SHL / SSHR / USHR by immediate. kind: 0 shl, 1 sshr, 2 ushr. */
static inline void v_shift(V128 *d, const V128 *pn, int shift, int sz, int kind, int n) {
    V128 a = *pn, r;
    int bits = 8 << sz;
    r.d[0] = 0; r.d[1] = 0;
    for (int i = 0; i < n; i++) {
        uint64_t x = vget(&a, sz, i), z;
        if (kind == 0) z = x << shift;
        else if (kind == 1) z = (uint64_t)(vsext(x, sz) >> (shift >= bits ? bits - 1 : shift));
        else z = shift >= bits ? 0 : x >> shift;
        vset(&r, sz, i, z);
    }
    *d = r;
}

#endif
