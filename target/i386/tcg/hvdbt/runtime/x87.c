/*
 * hvdbt: x87 instructions
 *
 * Copyright (c) 2026 nfzerox
 *
 * SPDX-License-Identifier: MIT
 */
/*
 * 80-bit arithmetic with integers. Every exception is masked here, TCG runs
 * the instruction otherwise, so each response is the masked one of the SDM.
 * All state is in CpuPage, and an instruction reads and writes it only here.
 */
#include "runtime.h"
#include "../x87.h"
#include "x87-trig.h"

#define c ((CpuPage *)(HVDBT_WINDOW + WINDOW_CPU))
/* The stack begins at the other end of this page. */
#define IMAGE ((uint8_t *)(HVDBT_WINDOW + WINDOW_SCRATCH + X87_IMAGE))
/* Exception flags of the operation, and C1 if it has rounded up */
#define xfl    (*(uint32_t *)(HVDBT_WINDOW + WINDOW_SCRATCH))
#define memcpy __builtin_memcpy
typedef unsigned __int128 u128;

typedef struct {
    uint64_t m;
    uint32_t se; /* sign and exponent, 16 bits */
} F;

enum {
    FE_I = 1,
    FE_D = 2,
    FE_Z = 4,
    FE_O = 8,
    FE_U = 0x10,
    FE_P = 0x20,
    FE_SF = 0x40,
    FE_ES = 0x80,
    FC0 = 0x100,
    FC1 = 0x200,
    FC2 = 0x400,
    FC3 = 0x4000,
    FB = 0x8000
};

#define BIT63  (1ULL << 63)
#define BIT62  (1ULL << 62)
#define EXPMAX 0x7FFF
#define BIAS   16383

static inline uint32_t f_exp(F a)
{
    return a.se & EXPMAX;
}

static inline uint32_t f_sign(F a)
{
    return a.se >> 15 & 1;
}

static inline bool f_unsupported(F a)
{
    return f_exp(a) && !(a.m & BIT63);
} /* unnormals, pseudo-NaNs, pseudo-infinities */

static inline bool f_isnan(F a)
{
    return f_exp(a) == EXPMAX && (a.m << 1);
}

static inline bool f_issnan(F a)
{
    return f_isnan(a) && !(a.m & BIT62);
}

static inline bool f_isinf(F a)
{
    return f_exp(a) == EXPMAX && !(a.m << 1);
}

static inline bool f_iszero(F a)
{
    return !f_exp(a) && !a.m;
}

static inline bool f_isdenorm(F a)
{
    return !f_exp(a) && a.m;
}

static inline F f_make(uint32_t sign, uint32_t exp, uint64_t m)
{
    return (F){ m, sign << 15 | exp };
}

static inline F f_indef(void)
{
    return f_make(1, EXPMAX, BIT63 | BIT62);
}

static inline F f_zero(uint32_t sign)
{
    return f_make(sign, 0, 0);
}

static inline F f_inf(uint32_t sign)
{
    return f_make(sign, EXPMAX, BIT63);
}

static inline F f_invalid(void)
{
    xfl |= FE_I;
    return f_indef();
}

/* Value is m / 2^63 * 2^(e - BIAS) with the top bit of m set. Not for zero. */
static inline int32_t f_unpack(F a, uint64_t *m)
{
    int32_t e = f_exp(a);
    *m = a.m;
    if (!e) {
        int s = __builtin_clzll(a.m);
        *m = a.m << s;
        e = 1 - s;
    }
    return e;
}

/*
 * Rounds at 24, 53 or 64 bits by RC and packs: the masked responses for
 * overflow and underflow included. Tiny is judged after rounding, as x87
 * does.
 */
static F round_pack(uint32_t sign, int32_t e, uint64_t s0, uint64_t s1,
                    int prec)
{
    uint32_t rc = c->fcw >> 10 & 3;
    uint64_t orig;
    if (prec != 64) {
        uint64_t mask = prec == 53 ? 0x7FF : 0xFFFFFFFFFFULL;
        uint64_t half = prec == 53 ? 0x400 : 0x8000000000ULL;
        s0 |= s1 != 0;
        uint64_t inc = rc == 0             ? half
                       : rc == 3           ? 0
                       : (rc == 2) != sign ? mask
                                           : 0;
        if ((uint32_t)(e - 1) >= 0x7FFD) {
            if (e > 0x7FFE || (e == 0x7FFE && s0 + inc < s0)) {
                xfl |= FE_O | FE_P;
                if (rc == 3 || (rc == 2 && sign) || (rc == 1 && !sign)) {
                    return f_make(sign, 0x7FFE, ~mask);
                }
                xfl |= FC1;
                return f_inf(sign);
            }
            if (e <= 0) {
                bool tiny = e < 0 || s0 + inc >= s0;
                int n = 1 - e;
                s0 = n > 63 ? s0 != 0 : s0 >> n | (s0 << (64 - n) != 0);
                uint64_t bits = s0 & mask;
                if (bits) {
                    xfl |= FE_P;
                    if (tiny) {
                        xfl |= FE_U;
                    }
                }
                orig = s0 & ~mask;
                s0 += inc;
                e = s0 >> 63;
                if (rc == 0 && bits == half) {
                    s0 &= ~(mask + 1);
                }
                s0 &= ~mask;
                if (s0 != orig) {
                    xfl |= FC1;
                }
                return f_make(sign, e, s0);
            }
        }
        uint64_t bits = s0 & mask;
        if (bits) {
            xfl |= FE_P;
        }
        orig = s0 & ~mask;
        s0 += inc;
        if (s0 < inc) {
            e++;
            s0 = BIT63;
            xfl |= FC1;
            return f_make(sign, e, s0);
        }
        if (rc == 0 && bits == half) {
            s0 &= ~(mask + 1);
        }
        s0 &= ~mask;
        if (s0 != orig) {
            xfl |= FC1;
        }
        return f_make(sign, s0 ? e : 0, s0);
    }
    bool inc = rc == 0   ? (int64_t)s1 < 0
               : rc == 3 ? false
                         : (rc == 2) != sign && s1;
    if ((uint32_t)(e - 1) >= 0x7FFD) {
        if (e > 0x7FFE || (e == 0x7FFE && s0 == ~0ULL && inc)) {
            xfl |= FE_O | FE_P;
            if (rc == 3 || (rc == 2 && sign) || (rc == 1 && !sign)) {
                return f_make(sign, 0x7FFE, ~0ULL);
            }
            xfl |= FC1;
            return f_inf(sign);
        }
        if (e <= 0) {
            bool tiny = e < 0 || !inc || s0 != ~0ULL;
            int n = 1 - e;
            if (n < 64) {
                s1 = s0 << (64 - n) | (s1 != 0);
                s0 >>= n;
            } else {
                s1 = n == 64 ? s0 | (s1 != 0) : (s0 | s1) != 0;
                s0 = 0;
            }
            if (s1) {
                xfl |= FE_P;
                if (tiny) {
                    xfl |= FE_U;
                }
            }
            inc = rc == 0   ? (int64_t)s1 < 0
                  : rc == 3 ? false
                            : (rc == 2) != sign && s1;
            e = 0;
            if (inc) {
                orig = s0;
                s0++;
                if (!(s1 << 1) && rc == 0) {
                    s0 &= ~1ULL;
                }
                if (s0 != orig) {
                    xfl |= FC1;
                }
                e = s0 >> 63;
            }
            return f_make(sign, e, s0);
        }
    }
    if (s1) {
        xfl |= FE_P;
    }
    if (inc) {
        orig = s0;
        s0++;
        if (!s0) {
            e++;
            s0 = BIT63;
            xfl |= FC1;
        } else {
            if (!(s1 << 1) && rc == 0) {
                s0 &= ~1ULL;
            }
            if (s0 != orig) {
                xfl |= FC1;
            }
        }
    } else if (!s0) {
        e = 0;
    }
    return f_make(sign, e, s0);
}

static inline int fcw_prec(void)
{
    uint32_t pc = c->fcw >> 8 & 3;
    return pc == 0 ? 24 : pc == 2 ? 53 : 64;
}

/*
 * Normalizes a 128-bit significand, top bit anywhere, and rounds. Zero is
 * the caller's business.
 */
static F norm_round(uint32_t sign, int32_t e, u128 s, int prec)
{
    uint64_t hi = (uint64_t)(s >> 64);
    int n = hi ? __builtin_clzll(hi) : 64 + __builtin_clzll((uint64_t)s);
    s <<= n;
    return round_pack(sign, e - n, (uint64_t)(s >> 64), (uint64_t)s, prec);
}

static F quiet(F a)
{
    if (f_issnan(a)) {
        xfl |= FE_I;
    }
    a.m |= BIT62;
    return a;
}

/*
 * The rules of SDM table 4-7: a QNaN beats an SNaN, the larger significand
 * beats the smaller, and on a tie the positive sign wins.
 */
static F pick_nan(F a, F b)
{
    if (!f_isnan(a)) {
        return quiet(b);
    }
    if (!f_isnan(b)) {
        return quiet(a);
    }
    bool sa = f_issnan(a), sb = f_issnan(b);
    xfl |= sa || sb ? FE_I : 0;
    F r;
    if (sa != sb) {
        r = sa ? b : a;
    } else if (a.m != b.m) {
        r = a.m > b.m ? a : b;
    } else {
        r = f_sign(a) ? b : a;
    }
    r.m |= BIT62;
    return r;
}

static inline void note_denormal(F a)
{
    if (f_isdenorm(a)) {
        xfl |= FE_D;
    }
}

static F f_add(F a, F b, bool subtract)
{
    if (f_unsupported(a) || f_unsupported(b)) {
        return f_invalid();
    }
    if (f_isnan(a) || f_isnan(b)) {
        return pick_nan(a, b);
    }
    note_denormal(a);
    note_denormal(b);
    uint32_t sb = f_sign(b) ^ subtract, sa = f_sign(a);
    if (f_isinf(a)) {
        if (f_isinf(b) && sa != sb) {
            return f_invalid();
        }
        return a;
    }
    if (f_isinf(b)) {
        return f_inf(sb);
    }
    bool za = f_iszero(a), zb = f_iszero(b);
    if (za && zb) {
        return f_zero(sa == sb ? sa : (c->fcw >> 10 & 3) == 1);
    }
    uint64_t ma = 0, mb = 0;
    int32_t ea = za ? 0 : f_unpack(a, &ma), eb = zb ? 0 : f_unpack(b, &mb);
    int prec = fcw_prec();
    if (za) {
        return round_pack(sb, eb, mb, 0, prec);
    }
    if (zb) {
        return round_pack(sa, ea, ma, 0, prec);
    }
    /*
     * A bit free on top for the carry, and 63 below the operands for guard
     * and sticky.
     */
    u128 x = (u128)ma << 63, y = (u128)mb << 63;
    int32_t e = ea, d = ea - eb;
    if (d < 0) {
        u128 t = x;
        x = y;
        y = t;
        uint32_t ts = sa;
        sa = sb;
        sb = ts;
        e = eb;
        d = -d;
    }
    if (d >= 127) {
        y = y != 0;
    } else if (d) {
        y = y >> d | ((y << (128 - d)) != 0);
    }
    u128 s;
    uint32_t sign = sa;
    if (sa == sb) {
        s = x + y;
    } else if (x >= y) {
        s = x - y;
    } else {
        s = y - x;
        sign = sb;
    }
    if (!s) {
        return f_zero((c->fcw >> 10 & 3) == 1);
    }
    return norm_round(sign, e + 1, s, prec);
}

static F f_mul(F a, F b)
{
    if (f_unsupported(a) || f_unsupported(b)) {
        return f_invalid();
    }
    if (f_isnan(a) || f_isnan(b)) {
        return pick_nan(a, b);
    }
    note_denormal(a);
    note_denormal(b);
    uint32_t sign = f_sign(a) ^ f_sign(b);
    if (f_isinf(a) || f_isinf(b)) {
        if (f_iszero(a) || f_iszero(b)) {
            return f_invalid();
        }
        return f_inf(sign);
    }
    if (f_iszero(a) || f_iszero(b)) {
        return f_zero(sign);
    }
    uint64_t ma, mb;
    int32_t ea = f_unpack(a, &ma), eb = f_unpack(b, &mb);
    return norm_round(sign, ea + eb - BIAS + 1, (u128)ma * mb, fcw_prec());
}

static F f_div(F a, F b)
{
    if (f_unsupported(a) || f_unsupported(b)) {
        return f_invalid();
    }
    if (f_isnan(a) || f_isnan(b)) {
        return pick_nan(a, b);
    }
    uint32_t sign = f_sign(a) ^ f_sign(b);
    if (f_iszero(b)) { /* #Z comes before #D */
        xfl &= ~(uint32_t)FE_D;
        if (f_iszero(a) || f_isinf(a)) {
            return f_iszero(a) ? f_invalid() : f_inf(sign);
        }
        xfl |= FE_Z;
        return f_inf(sign);
    }
    note_denormal(a);
    note_denormal(b);
    if (f_isinf(a)) {
        if (f_isinf(b)) {
            return f_invalid();
        }
        return f_inf(sign);
    }
    if (f_isinf(b)) {
        return f_zero(sign);
    }
    if (f_iszero(a)) {
        return f_zero(sign);
    }
    uint64_t ma, mb;
    int32_t e = f_unpack(a, &ma) + BIAS;
    e -= f_unpack(b, &mb);
    /*
     * The dividend is less than the divisor, so that the quotient fits 64
     * bits: one more bit comes from the remainder.
     */
    uint64_t rem, s0, s1, hi = ma, lo = 0;
    if (ma >= mb) {
        lo = ma << 63;
        hi = ma >> 1;
    } else {
        e--;
    }
    s0 = div_128_by_64(hi, lo, mb, &rem);
    /*
     * What remains, doubled, against the divisor: the first bit that is cut
     * off, and whether any other is set.
     */
    s1 = rem >> 63 || rem << 1 >= mb ? BIT63 | (rem << 1 != mb || rem >> 63)
                                     : rem != 0;
    return round_pack(sign, e, s0, s1, fcw_prec());
}

static F f_sqrt(F a)
{
    if (f_unsupported(a)) {
        return f_invalid();
    }
    if (f_isnan(a)) {
        return quiet(a);
    }
    if (f_iszero(a)) {
        return a;
    }
    if (f_sign(a)) {
        return f_invalid();
    }
    if (f_isinf(a)) {
        return a;
    }
    note_denormal(a);
    uint64_t m;
    int32_t e = f_unpack(a, &m) - BIAS;
    /*
     * Two integer bits and 64 of fraction: an even exponent, and the first
     * root bit is always one.
     */
    u128 n = (u128)m << 1;
    if (e & 1) {
        n <<= 1;
        e--;
    }
    u128 rem = 0, root = 0;
    for (int i = 0; i < 65; i++) {
        int shift = 64 - 2 * i;
        uint32_t two = shift >= 0 ? (uint32_t)(n >> shift) & 3 : 0;
        rem = rem << 2 | two;
        u128 trial = root << 2 | 1;
        root <<= 1;
        if (rem >= trial) {
            rem -= trial;
            root |= 1;
        }
    }
    uint64_t s0 = (uint64_t)(root >> 1);
    uint64_t s1 = (uint64_t)root << 63 | (rem != 0);
    return round_pack(0, e / 2 + BIAS, s0, s1, fcw_prec());
}

/*
 * fprem and fprem1. *cc: the condition codes, from the low quotient bits or
 * C2 for a partial remainder. How far a partial one goes is what QEMU does,
 * and it says Intel does too.
 */
static F f_rem(F a, F b, bool nearest, uint32_t *cc)
{
    *cc = 0;
    if (f_unsupported(a) || f_unsupported(b)) {
        return f_invalid();
    }
    if (f_isnan(a) || f_isnan(b)) {
        return pick_nan(a, b);
    }
    if (f_isinf(a) || f_iszero(b)) {
        return f_invalid();
    }
    note_denormal(a);
    note_denormal(b);
    if (f_iszero(a)) {
        return a;
    }
    uint64_t ma, mb;
    uint32_t sign = f_sign(a);
    int32_t ea = f_unpack(a, &ma);
    if (f_isinf(b)) {
        return round_pack(sign, ea, ma, 0, 64);
    }
    int32_t eb = f_unpack(b, &mb), diff = ea - eb;
    if (diff < 0 && (!nearest || diff < -1)) {
        return round_pack(sign, ea, ma, 0, 64);
    }
    bool partial = diff >= 64;
    int steps = partial ? 32 + diff % 32 : diff;
    /* the remainder's scale, the divisor's at the last step */
    int32_t eres = ea - steps;
    u128 r = ma;
    uint64_t q = 0;
    if (diff >= 0) {
        for (int i = 0; i <= steps; i++) {
            q <<= 1;
            if (r >= mb) {
                r -= mb;
                q |= 1;
            }
            if (i < steps) {
                r <<= 1;
            }
        }
    } else {
        r = ma;
        eres = ea;
    }
    if (nearest && !partial) {
        u128 d = diff < 0 ? (u128)mb << 1 : mb;
        u128 twice = r << 1;
        if (twice > d || (twice == d && (q & 1))) {
            r = d - r;
            sign ^= 1;
            q++;
        }
    }
    if (partial) {
        *cc = FC2;
    } else {
        *cc = (q & 4 ? FC0 : 0) | (q & 2 ? FC3 : 0) | (q & 1 ? FC1 : 0);
    }
    if (!r) {
        return f_zero(f_sign(a));
    }
    return norm_round(sign, eres + 64, r, 64);
}

/*
 * Rounds to an integer value by rc, for frndint and the integer stores.
 * Returns the magnitude; sets *inexact and *up.
 */
static uint64_t to_integer(F a, uint32_t rc, bool *inexact, bool *up,
                           bool *too_big)
{
    *inexact = *up = *too_big = false;
    uint32_t sign = f_sign(a);
    if (f_iszero(a)) {
        return 0;
    }
    int32_t e = (int32_t)f_exp(a) - BIAS;
    if (e >= 64) {
        *too_big = true;
        return 0;
    }
    uint64_t v, rest;
    int shift = 63 - e;
    if (shift == 0) {
        v = a.m;
        rest = 0;
    } else if (shift >= 64) {
        v = 0;
        rest = shift == 64 ? a.m : 1; /* sticky alone, below one half */
    } else {
        v = a.m >> shift;
        rest = a.m << (64 - shift);
    }
    if (!rest) {
        return v;
    }
    *inexact = true;
    bool inc = rc == 0   ? rest > BIT63 || (rest == BIT63 && (v & 1))
               : rc == 3 ? false
                         : (rc == 2) != sign;
    if (inc) {
        v++;
        *up = true;
        if (!v) {
            *too_big = true;
        }
    }
    return v;
}

static F f_rndint(F a)
{
    if (f_unsupported(a)) {
        return f_invalid();
    }
    if (f_isnan(a)) {
        return quiet(a);
    }
    if (f_isinf(a) || f_iszero(a)) {
        return a;
    }
    note_denormal(a);
    if (f_exp(a) >= BIAS + 63) {
        return a;
    }
    bool inexact, up, big;
    uint64_t v = to_integer(a, c->fcw >> 10 & 3, &inexact, &up, &big);
    if (inexact) {
        xfl |= FE_P | (up ? FC1 : 0);
    }
    if (!v) {
        return f_zero(f_sign(a));
    }
    int n = __builtin_clzll(v);
    return f_make(f_sign(a), BIAS + 63 - n, v << n);
}

static F f_scale(F a, F b)
{
    if (f_unsupported(a) || f_unsupported(b)) {
        return f_invalid();
    }
    if (f_isnan(a) || f_isnan(b)) {
        return pick_nan(a, b);
    }
    note_denormal(a);
    note_denormal(b);
    if (f_isinf(b)) {
        if (f_sign(b)) {
            if (f_isinf(a)) {
                return f_invalid();
            }
            return f_zero(f_sign(a));
        }
        if (f_iszero(a)) {
            return f_invalid();
        }
        return f_inf(f_sign(a));
    }
    if (f_isinf(a) || f_iszero(a)) {
        return a;
    }
    int32_t n = 0;
    if (f_exp(b) >= BIAS + 16) {
        n = f_sign(b) ? -0x10000 : 0x10000;
    } else if (f_exp(b) >= BIAS) {
        n = (int32_t)(b.m >> (BIAS + 63 - f_exp(b)));
        if (f_sign(b)) {
            n = -n;
        }
    }
    uint64_t m;
    int32_t e = f_unpack(a, &m);
    return round_pack(f_sign(a), e + n, m, 0, 64);
}

/*
 * A float or double to ext, exact, an SNaN staying signalling for whoever
 * uses it. A denormal reports #D.
 */
static F from_fp(uint64_t v, int fraction, int exp_bits)
{
    uint32_t sign = v >> (fraction + exp_bits) & 1;
    uint32_t exp = v >> fraction & ((1u << exp_bits) - 1);
    uint64_t frac = v & ((1ULL << fraction) - 1);
    uint32_t emax = (1u << exp_bits) - 1;
    if (exp == emax) {
        if (!frac) {
            return f_inf(sign);
        }
        return f_make(sign, EXPMAX, BIT63 | frac << (63 - fraction));
    }
    int32_t bias = (1 << (exp_bits - 1)) - 1;
    if (!exp) {
        if (!frac) {
            return f_zero(sign);
        }
        xfl |= FE_D;
        int n = __builtin_clzll(frac);
        return f_make(sign,
                      (uint32_t)(BIAS - bias + 1 + (64 - n - 1) - fraction),
                      frac << n);
    }
    return f_make(sign, (uint32_t)((int32_t)exp - bias + BIAS),
                  BIT63 | frac << (63 - fraction));
}

/*
 * Ext to a float or double, with the responses for overflow and underflow.
 * Rounds by RC; PC doesn't apply.
 */
static uint64_t to_fp(F a, int fraction, int exp_bits)
{
    uint32_t sign = f_sign(a);
    uint64_t sbit = (uint64_t)sign << (fraction + exp_bits);
    uint32_t emax = (1u << exp_bits) - 1;
    uint64_t quiet_nan = (uint64_t)emax << fraction | 1ULL << (fraction - 1);
    if (f_unsupported(a)) {
        xfl |= FE_I;
        return 1ULL << (fraction + exp_bits) | quiet_nan;
    }
    if (f_isnan(a)) {
        if (f_issnan(a)) {
            xfl |= FE_I;
        }
        return sbit | quiet_nan | (a.m << 1 >> (64 - fraction));
    }
    if (f_isinf(a)) {
        return sbit | (uint64_t)emax << fraction;
    }
    if (f_iszero(a)) {
        return sbit;
    }
    uint64_t s;
    int32_t e = f_unpack(a, &s) - BIAS + (1 << (exp_bits - 1)) - 1;
    uint32_t rc = c->fcw >> 10 & 3;
    int shift = 63 - fraction;
    uint64_t mask = (1ULL << shift) - 1, half = 1ULL << (shift - 1);
    uint64_t inc = rc == 0 ? half : rc == 3 ? 0 : (rc == 2) != sign ? mask : 0;
    if (e >= (int32_t)emax - 1 && (e > (int32_t)emax - 1 || s + inc < s)) {
        xfl |= FE_O | FE_P;
        if (rc == 3 || (rc == 2 && sign) || (rc == 1 && !sign)) {
            return sbit | ((uint64_t)(emax - 1) << fraction |
                           ((1ULL << fraction) - 1));
        }
        xfl |= FC1;
        return sbit | (uint64_t)emax << fraction;
    }
    uint64_t orig;
    if (e <= 0) {
        bool tiny = e < 0 || s + inc >= s;
        int n = 1 - e;
        s = n > 63 ? 1 : s >> n | (s << (64 - n) != 0);
        uint64_t bits = s & mask;
        if (bits) {
            xfl |= FE_P;
            if (tiny) {
                xfl |= FE_U;
            }
        }
        orig = s & ~mask;
        s += inc;
        if (rc == 0 && bits == half) {
            s &= ~(mask + 1);
        }
        s &= ~mask;
        if (s != orig) {
            xfl |= FC1;
        }
        /* a carry into the hidden bit lands in the exponent, as it should */
        return sbit | s >> shift;
    }
    uint64_t bits = s & mask;
    if (bits) {
        xfl |= FE_P;
    }
    orig = s & ~mask;
    s += inc;
    if (s < inc) { /* carried out of the top */
        xfl |= FC1;
        return sbit | (uint64_t)(e + 1) << fraction;
    }
    if (rc == 0 && bits == half) {
        s &= ~(mask + 1);
    }
    s &= ~mask;
    if (s != orig) {
        xfl |= FC1;
    }
    return sbit | (((uint64_t)(e - 1) << fraction) + (s >> shift));
}

static inline F f_load(F a)
{
    return f_isnan(a) ? quiet(a) : a;
}

static F from_int(int64_t v)
{
    if (!v) {
        return f_zero(0);
    }
    uint32_t sign = v < 0;
    uint64_t m = sign ? 0 - (uint64_t)v : (uint64_t)v;
    int n = __builtin_clzll(m);
    return f_make(sign, BIAS + 63 - n, m << n);
}

/* Stores as a signed integer of this many bits, or its indefinite on #IA. */
static uint64_t to_int(F a, int bits, uint32_t rc)
{
    uint64_t indefinite = 1ULL << (bits - 1);
    if (f_unsupported(a) || f_isnan(a) || f_isinf(a)) {
        xfl |= FE_I;
        return indefinite;
    }
    bool inexact, up, big;
    uint64_t v = to_integer(a, rc, &inexact, &up, &big);
    if (big || v > (f_sign(a) ? indefinite : indefinite - 1)) {
        xfl |= FE_I;
        return indefinite;
    }
    if (inexact) {
        xfl |= FE_P | (up ? FC1 : 0);
    }
    v = f_sign(a) ? 0 - v : v;
    return bits == 64 ? v : v & ((1ULL << bits) - 1);
}

/* 0 greater, 1 less, 2 equal, 3 unordered, as ST0 against the other. */
static uint32_t f_cmp(F a, F b, bool quiet_only)
{
    if (f_unsupported(a) || f_unsupported(b)) {
        xfl |= FE_I;
        return 3;
    }
    if (f_isnan(a) || f_isnan(b)) {
        if (!quiet_only || f_issnan(a) || f_issnan(b)) {
            xfl |= FE_I;
        }
        return 3;
    }
    note_denormal(a);
    note_denormal(b);
    bool za = f_iszero(a), zb = f_iszero(b);
    if (za && zb) {
        return 2;
    }
    uint32_t sa = f_sign(a), sb = f_sign(b);
    if (za) {
        return sb ? 0 : 1;
    }
    if (zb) {
        return sa ? 1 : 0;
    }
    if (sa != sb) {
        return sa ? 1 : 0;
    }
    uint64_t ma, mb;
    int32_t ea = f_isinf(a) ? 0x10000 : f_unpack(a, &ma),
            eb = f_isinf(b) ? 0x10000 : f_unpack(b, &mb);
    if (ea == 0x10000) {
        ma = BIT63;
    }
    if (eb == 0x10000) {
        mb = BIT63;
    }
    if (ea == eb && ma == mb) {
        return 2;
    }
    bool less = ea < eb || (ea == eb && ma < mb);
    return less != (bool)sa ? 1 : 0;
}

/* ---- The stack ---- */
static inline F reg_get(uint32_t phys)
{
    return (F){ c->mm[phys], c->fp_exp[phys] };
}

static inline void reg_set(uint32_t phys, F v)
{
    c->mm[phys] = v.m;
    c->fp_exp[phys] = (uint16_t)v.se;
}

typedef struct {
    /* working copies: a store commits them after its memory access */
    uint32_t top, tags, fsw;
} X87;

/* ES and B say whether there is a flag which is not masked. */
static void update_es(X87 *s)
{
    if (s->fsw & ~c->fcw & 0x3F) {
        s->fsw |= FE_ES | FB;
    } else {
        s->fsw &= ~(FE_ES | FB);
    }
}

static inline uint32_t st_phys(const X87 *s, uint32_t i)
{
    return (s->top + i) & 7;
}

static inline bool st_empty(const X87 *s, uint32_t i)
{
    return !(s->tags >> st_phys(s, i) & 1);
}

static inline F st_get(const X87 *s, uint32_t i)
{
    return reg_get(st_phys(s, i));
}

static inline void st_set(X87 *s, uint32_t i, F v)
{
    uint32_t p = st_phys(s, i);
    reg_set(p, v);
    s->tags |= 1u << p;
}

static inline void st_pop(X87 *s)
{
    s->tags &= ~(1u << s->top);
    s->top = (s->top + 1) & 7;
}

static inline void underflow(void)
{
    xfl |= FE_I | FE_SF;
}

/*
 * Stack overflow: register 7 from TOP is in use. The masked response loads
 * the indefinite instead of the value, in place.
 */
static inline void st_push(X87 *s, F v)
{
    s->top = (s->top - 1) & 7;
    bool over = s->tags >> s->top & 1;
    if (over) {
        xfl |= FE_I | FE_SF | FC1;
        v = f_indef();
    }
    st_set(s, 0, v);
}

static inline bool st_full(const X87 *s);

/* FLD: a full stack comes before a denormal or a signalling NaN. */
static void push_fp(X87 *s, uint64_t v, int fraction, int exp_bits)
{
    if (st_full(s)) {
        st_push(s, f_indef());
    } else {
        st_push(s, f_load(from_fp(v, fraction, exp_bits)));
    }
}

static inline bool st_full(const X87 *s)
{
    return s->tags >> ((s->top - 1) & 7) & 1;
}

/* kind as modrm reg: 0 add, 1 mul, 4 sub, 5 subr, 6 div, 7 divr */
static F arith(uint32_t kind, F a, F b)
{
    switch (kind) {
    case 0:
        return f_add(a, b, false);
    case 1:
        return f_mul(a, b);
    case 4:
        return f_add(a, b, true);
    case 5:
        return f_add(b, a, true);
    case 6:
        return f_div(a, b);
    default:
        return f_div(b, a);
    }
}

static inline void set_cc(X87 *s, uint32_t result)
{
    static const uint16_t codes[4] = { 0, FC0, FC3, FC3 | FC2 | FC0 };
    s->fsw = (s->fsw & ~(FC0 | FC2 | FC3)) | codes[result];
}

/* CF, ZF, PF in the lazy forms; OF, SF and AF clear. */
static void set_rflags_cmp(HelperFrame *f, uint32_t result)
{
    static const uint8_t zpc[4] = { 0, 1, 4, 7 }; /* bits: CF 1, PF 2, ZF 4 */
    uint64_t nzcv = 0;
    if (!(zpc[result] & 1)) {
        nzcv |= 1ULL << 29;
    }
    if (zpc[result] & 4) {
        nzcv |= 1ULL << 30;
    }
    f->nzcv = nzcv;
    f->pf = f->af = zpc[result] & 2 ? 0 : 1;
}

/* 0 CF, 1 ZF, 2 CF or ZF, 3 PF */
static bool rflags_cond(const HelperFrame *f, uint32_t which)
{
    bool cf = !(f->nzcv & NZCV_C), zf = f->nzcv & NZCV_Z;
    switch (which) {
    case 0:
        return cf;
    case 1:
        return zf;
    case 2:
        return cf || zf;
    default: {
        uint32_t p = (uint32_t)f->pf & 0xFF;
        p ^= p >> 4;
        p ^= p >> 2;
        p ^= p >> 1;
        return !(p & 1);
    }
    }
}

/*
 * To the nearest. round 2: RC up takes the next value. round 1: RC down and
 * chop take the one before.
 */
static const struct {
    uint64_t m;
    uint32_t se, round;
} fp_consts[7] = {
    { BIT63, 0x3FFF, 0 },
    { 0xD49A784BCD1B8AFEULL, 0x4000, 2 }, /* log2(10) */
    { 0xB8AA3B295C17F0BCULL, 0x3FFF, 1 }, /* log2(e) */
    { 0xC90FDAA22168C235ULL, 0x4000, 1 }, /* pi */
    { 0x9A209A84FBCFF799ULL, 0x3FFD, 1 }, /* log10(2) */
    { 0xB17217F7D1CF79ACULL, 0x3FFE, 1 }, /* ln(2) */
    { 0, 0, 0 },
};

static uint32_t full_tag(const X87 *s)
{
    uint32_t tag = 0;
    for (int i = 7; i >= 0; i--) {
        tag <<= 2;
        if (!(s->tags >> i & 1)) {
            tag |= 3;
            continue;
        }
        F r = reg_get((uint32_t)i);
        if (f_iszero(r)) {
            tag |= 1;
        } else if (!f_exp(r) || f_exp(r) == EXPMAX || !(r.m & BIT63)) {
            tag |= 2;
        }
    }
    return tag;
}

static void x87_fninit(X87 *s)
{
    c->fcw = 0x37F;
    s->fsw = 0;
    s->top = 0;
    s->tags = 0;
    c->fop = 0;
    c->fip = 0;
    c->fdp = 0;
    c->fcs = 0;
    c->fds = 0;
}

/*
 * The images of fnstenv and fldenv. fnsave and frstor add the registers
 * after them.
 */
static void env_put(uint8_t *p, const X87 *s)
{
    uint32_t image[7] = {
        c->fcw | 0xFFFF0000u,
        s->fsw | s->top << 11 | 0xFFFF0000u,
        full_tag(s) | 0xFFFF0000u,
        (uint32_t)c->fip,
        c->fcs | (uint32_t)c->fop << 16,
        (uint32_t)c->fdp,
        c->fds | 0xFFFF0000u,
    };
    memcpy(p, image, sizeof(image));
}

static void env_get(const uint8_t *p, X87 *s)
{
    uint32_t image[7];
    memcpy(image, p, sizeof(image));
    c->fcw = (image[0] & 0x1F3F) | 0x40;
    s->fsw = image[1] & 0xFFFF & ~0x3800u;
    s->top = image[1] >> 11 & 7;
    c->fip = image[3];
    c->fcs = (uint16_t)image[4];
    c->fop = image[4] >> 16 & 0x7FF;
    c->fdp = image[5];
    c->fds = (uint16_t)image[6];
    s->tags = 0;
    for (int i = 0; i < 8; i++) {
        if ((image[2] >> (2 * i) & 3) != 3) {
            s->tags |= 1u << i;
        }
    }
    update_es(s);
}

/*
 * FNSTENV and FNSAVE have the image in the scratch page, from where the
 * block copies it to the guest. The state changes when that is done, in
 * another call. For FLDENV and FRSTOR the block copies the other way first.
 */
static void image_store(X87 *s, bool full)
{
    uint8_t *p = IMAGE;
    env_put(p, s);
    for (uint32_t i = 0; full && i < 8; i++) {
        F r = st_get(s, i);
        memcpy(p + 28 + i * 10, &r.m, 8);
        memcpy(p + 36 + i * 10, &r.se, 2);
    }
}

static void image_load(X87 *s, bool full)
{
    const uint8_t *p = IMAGE;
    env_get(p, s);
    for (uint32_t i = 0; full && i < 8; i++) {
        F r = { 0 };
        memcpy(&r.m, p + 28 + i * 10, 8);
        memcpy(&r.se, p + 36 + i * 10, 2);
        reg_set(st_phys(s, i), r);
    }
}

static F bcd_load(uint64_t lo, uint64_t hi)
{
    uint64_t v = 0;
    for (int i = 8; i >= 0; i--) {
        uint32_t b = (uint32_t)((i == 8 ? hi : lo >> (8 * i)) & 0xFF);
        v = v * 100 + (b >> 4) * 10 + (b & 15);
    }
    F r = from_int((int64_t)v);
    if (hi & 0x8000) {
        r.se |= 0x8000;
    }
    return r;
}

static void bcd_store(F a, uint64_t *lo, uint64_t *hi)
{
    uint64_t v = 0;
    if (!f_unsupported(a) && !f_isnan(a) && !f_isinf(a)) {
        bool inexact, up, big;
        v = to_integer(a, c->fcw >> 10 & 3, &inexact, &up, &big);
        if (!big && v < 1000000000000000000ULL) {
            if (inexact) {
                xfl |= FE_P | (up ? FC1 : 0);
            }
            uint64_t packed = 0;
            for (int i = 0; i < 9; i++) {
                uint32_t d = (uint32_t)(v % 100);
                v /= 100;
                d = (d / 10) << 4 | (d % 10);
                if (i == 8) {
                    *hi = d;
                } else {
                    packed |= (uint64_t)d << (8 * i);
                }
            }
            *lo = packed;
            *hi |= f_sign(a) ? 0x8000 : 0;
            return;
        }
    }
    xfl |= FE_I;
    *lo = 0xC000000000000000ULL;
    *hi = 0xFFFF;
}

/*
 * Whether TCG has to run the instruction: with an exception that is not
 * masked, or one that is pending, only TCG raises #MF.
 */
static bool needs_tcg(uint32_t op)
{
    uint32_t esc = op >> 8 & 7, reg = op >> 3 & 7;
    if (op == X87_FWAIT) {
        return c->fsw & FE_ES;
    }
    if ((op & 0xFF) < 0xC0 && (esc == 1 || esc == 5) && (op & 0xFF) >> 3 >= 4) {
        /*
         * FNSTENV, FNSTCW, FNSAVE and FNSTSW do not wait. FLDENV, FLDCW and
         * FRSTOR do.
         */
        return reg < 6 && (c->fsw & FE_ES);
    }
    /* FNSTSW AX, FNCLEX, FNINIT */
    if (op == 0x7E0 || op == 0x3E2 || op == 0x3E3) {
        return false;
    }
    return (c->fcw & 0x3F) != 0x3F || (c->fsw & FE_ES);
}

/*
 * One instruction. x22: the last three bits of the first byte, and the ModRM
 * byte, or X87_FWAIT; x23: its address; x16, x17: the memory operand; x24:
 * where that is, in its segment. Returns 1 in x22 if TCG has to run it, and
 * then nothing has changed. A store returns the operand in x16 and x17, and in
 * x23 what the block writes to CpuPage.fp_top, fp_tags and fsw after the store.
 * Then it also writes the address and opcode of the instruction.
 */
void helper_x87(HelperFrame *f)
{
    uint32_t op = (uint32_t)f->x22;
    if (op & X87_COMMIT) { /* FNSTENV and FNSAVE, after the copy */
        if (op & X87_FULL) {
            X87 s;
            x87_fninit(&s);
            c->fp_top = 0;
            c->fp_tags = 0;
            c->fsw = 0;
        } else {
            c->fcw |= 0x3F;
            c->fsw &= ~(FE_ES | FB);
        }
        return;
    }
    if (needs_tcg(op)) {
        f->x22 = 1;
        return;
    }
    f->x22 = 0;
    if (op == X87_FWAIT) {
        return;
    }
    uint32_t esc = op >> 8 & 7, m = op & 0xFF, reg = m >> 3 & 7, rm = m & 7;
    bool mem = m < 0xC0;
    bool control =
        mem ? (esc == 1 && reg >= 4) || (esc == 5 && reg >= 4)
            : (esc == 3 && (m == 0xE2 || m == 0xE3)) || (esc == 7 && m == 0xE0);
    X87 st = { c->fp_top & 7u, c->fp_tags, c->fsw }, *s = &st;
    uint64_t v = f->x[16], hi = f->x[17];
    bool store = false, pop = false, c1_kept = control;
    uint64_t out = 0, out_hi = 0;
    xfl = 0;
    if (mem) {
        switch (esc << 3 | reg) {
        case 0x08: /* fld m32 */
            push_fp(s, v, 23, 8);
            break;
        case 0x28: /* fld m64 */
            push_fp(s, v, 52, 11);
            break;
        case 0x18: /* fild m32 */
            st_push(s, from_int((int32_t)v));
            break;
        case 0x38: /* fild m16 */
            st_push(s, from_int((int16_t)v));
            break;
        case 0x3D: /* fild m64 */
            st_push(s, from_int((int64_t)v));
            break;
        case 0x1D: /* fld m80 */
            st_push(s, (F){ v, (uint32_t)hi & 0xFFFF });
            break;
        case 0x3C: /* fbld */
            st_push(s, bcd_load(v, hi));
            break;
        case 0x0D: /* fldcw */
            c->fcw = ((uint16_t)v & 0x1F3F) | 0x40;
            update_es(s);
            break;
        case 0x0F: /* fnstcw */
            store = true;
            out = c->fcw;
            break;
        case 0x2F: /* fnstsw */
            store = true;
            out = st.fsw | st.top << 11;
            break;
        case 0x0C:
        case 0x2C:
            image_load(s, esc == 5);
            break;
        case 0x0E:
        case 0x2E:
            image_store(s, esc == 5);
            break;
        case 0x0A:
        case 0x0B: /* fst, fstp m32 */
        case 0x2A:
        case 0x2B: /* m64 */
        case 0x19:
        case 0x1A:
        case 0x1B: /* fisttp, fist, fistp m32 */
        case 0x29: /* fisttp m64 */
        case 0x39:
        case 0x3A:
        case 0x3B:   /* fisttp, fist, fistp m16 */
        case 0x3F:   /* fistp m64 */
        case 0x1F:   /* fstp m80 */
        case 0x3E: { /* fbstp */
            uint32_t form = esc << 3 | reg;
            store = true;
            pop =
                !(form == 0x0A || form == 0x2A || form == 0x1A || form == 0x3A);
            bool empty = st_empty(s, 0);
            F a = empty ? f_indef() : st_get(s, 0);
            if (empty) {
                underflow();
            }
            uint32_t rc = c->fcw >> 10 & 3;
            switch (form) {
            case 0x0A:
            case 0x0B:
                out = to_fp(a, 23, 8);
                break;
            case 0x2A:
            case 0x2B:
                out = to_fp(a, 52, 11);
                break;
            case 0x19:
                out = to_int(a, 32, 3);
                break;
            case 0x1A:
            case 0x1B:
                out = to_int(a, 32, rc);
                break;
            case 0x29:
                out = to_int(a, 64, 3);
                break;
            case 0x39:
                out = to_int(a, 16, 3);
                break;
            case 0x3A:
            case 0x3B:
                out = to_int(a, 16, rc);
                break;
            case 0x3F:
                out = to_int(a, 64, rc);
                break;
            case 0x1F:
                out = a.m;
                out_hi = a.se;
                break;
            default:
                bcd_store(a, &out, &out_hi);
                break;
            }
            break;
        }
        default: { /* the arithmetic group, D8, DA, DC, DE */
            F b = esc == 0   ? from_fp(v, 23, 8)
                  : esc == 4 ? from_fp(v, 52, 11)
                  : esc == 2 ? from_int((int32_t)v)
                             : from_int((int16_t)v);
            bool empty = st_empty(s, 0);
            if (!empty &&
                (f_isnan(st_get(s, 0)) || f_unsupported(st_get(s, 0)))) {
                /* these come ahead of a denormal operand */
                xfl &= ~(uint32_t)FE_D;
            }
            if (reg == 2 || reg == 3) {
                if (empty) {
                    xfl = FE_I | FE_SF;
                    set_cc(s, 3);
                } else {
                    set_cc(s, f_cmp(st_get(s, 0), b, false));
                }
                pop = reg == 3;
            } else if (empty) {
                xfl = FE_I | FE_SF;
                st_set(s, 0, f_indef());
            } else {
                st_set(s, 0, arith(reg, st_get(s, 0), b));
            }
            break;
        }
        }
    } else {
        bool e0 = st_empty(s, 0), ei = st_empty(s, rm);
        F a = st_get(s, 0), b = st_get(s, rm);
        switch (esc) {
        case 0: /* D8 */
            if (reg == 2 || reg == 3) {
                if (e0 || ei) {
                    underflow();
                    set_cc(s, 3);
                } else {
                    set_cc(s, f_cmp(a, b, false));
                }
                pop = reg == 3;
            } else if (e0 || ei) {
                underflow();
                st_set(s, 0, f_indef());
            } else {
                st_set(s, 0, arith(reg, a, b));
            }
            break;
        case 1:             /* D9 */
            if (reg == 0) { /* fld st(i) */
                if (ei) {
                    underflow();
                    b = f_indef();
                }
                st_push(s, b);
            } else if (reg == 1) { /* fxch */
                if (e0 || ei) {
                    underflow();
                    if (e0) {
                        a = f_indef();
                    }
                    if (ei) {
                        b = f_indef();
                    }
                }
                st_set(s, 0, b);
                st_set(s, rm, a);
            } else if (m == 0xD0) {
            } else if (m == 0xE0 || m == 0xE1) { /* fchs, fabs */
                if (e0) {
                    underflow();
                    st_set(s, 0, f_indef());
                } else {
                    a.se = m == 0xE0 ? a.se ^ 0x8000 : a.se & 0x7FFF;
                    st_set(s, 0, a);
                }
            } else if (m == 0xE4) { /* ftst */
                if (e0) {
                    underflow();
                    set_cc(s, 3);
                } else {
                    set_cc(s, f_cmp(a, f_zero(0), false));
                }
            } else if (m == 0xE5) { /* fxam */
                uint32_t cc = FC1 * f_sign(a);
                if (e0) {
                    cc |= FC3 | FC0;
                } else if (f_iszero(a)) {
                    cc |= FC3;
                } else if (f_unsupported(a)) {
                    /* no flag */
                } else if (f_isnan(a)) {
                    cc |= FC0;
                } else if (f_isinf(a)) {
                    cc |= FC2 | FC0;
                } else if (!f_exp(a)) {
                    cc |= FC3 | FC2;
                } else {
                    cc |= FC2;
                }
                st.fsw = (st.fsw & ~(FC0 | FC1 | FC2 | FC3)) | cc;
                c1_kept = true;
                /* fld1, fldl2t, fldl2e, fldpi, fldlg2, fldln2, fldz */
            } else if (m >= 0xE8 && m <= 0xEE) {
                F k = { fp_consts[m - 0xE8].m, fp_consts[m - 0xE8].se };
                uint32_t rc = c->fcw >> 10 & 3,
                         adjust = fp_consts[m - 0xE8].round;
                if (adjust == 2 && rc == 2) {
                    k.m++;
                } else if (adjust == 1 && (rc == 1 || rc == 3)) {
                    k.m--;
                }
                st_push(s, k);
            } else if (m == 0xF4) { /* fxtract */
                if (e0) {
                    underflow();
                    st_set(s, 0, f_indef());
                    st_push(s, f_indef());
                    /* ST7 in use, so the result has nowhere to go */
                } else if (st_full(s)) {
                    xfl |= FE_I | FE_SF | FC1;
                    st_set(s, 0, f_indef());
                    st_push(s, f_indef());
                } else if (f_unsupported(a)) {
                    xfl |= FE_I;
                    st_set(s, 0, f_indef());
                    st_push(s, f_indef());
                } else if (f_isnan(a)) {
                    a = quiet(a);
                    st_set(s, 0, a);
                    st_push(s, a);
                } else if (f_iszero(a)) {
                    xfl |= FE_Z;
                    st_set(s, 0, f_inf(1));
                    st_push(s, a);
                } else if (f_isinf(a)) {
                    st_set(s, 0, f_inf(0));
                    st_push(s, a);
                } else {
                    note_denormal(a);
                    uint64_t sig;
                    int32_t e = f_unpack(a, &sig);
                    st_set(s, 0, from_int(e - BIAS));
                    st_push(s, f_make(f_sign(a), BIAS, sig));
                }
            } else if (m == 0xF5 || m == 0xF8) { /* fprem1, fprem */
                uint32_t cc = 0;
                F b1 = st_get(s, 1);
                st.fsw &= ~(FC0 | FC1 | FC2 | FC3);
                if (e0 || st_empty(s, 1)) {
                    underflow();
                    st_set(s, 0, f_indef());
                } else {
                    st_set(s, 0, f_rem(a, b1, m == 0xF5, &cc));
                    st.fsw |= cc;
                }
                c1_kept = true;
            } else if (m == 0xF6 || m == 0xF7) { /* fdecstp, fincstp */
                st.top = (st.top + (m == 0xF7 ? 1 : 7)) & 7;
            } else if (m == 0xFA || m == 0xFC) { /* fsqrt, frndint */
                if (e0) {
                    underflow();
                    st_set(s, 0, f_indef());
                } else {
                    st_set(s, 0, m == 0xFA ? f_sqrt(a) : f_rndint(a));
                }
            } else if (m == 0xFD) { /* fscale */
                if (e0 || st_empty(s, 1)) {
                    underflow();
                    st_set(s, 0, f_indef());
                } else {
                    st_set(s, 0, f_scale(a, st_get(s, 1)));
                }
            } else if (m == 0xFE || m == 0xFF) { /* fsin, fcos */
                /*
                 * Ordinary arguments only (see x87-trig.h); the rest, an
                 * empty ST0 among them, are TCG's as before. The result
                 * is rounded to 64 bits under RC: PC does not apply to
                 * transcendentals.
                 */
                trig_u128 mag;
                bool neg;
                if (e0 || f_isdenorm(a) || f_unsupported(a) ||
                    f_exp(a) == EXPMAX || f_iszero(a) ||
                    !x87_trig_q127(a.m, (int32_t)f_exp(a) - BIAS, m == 0xFF,
                                   &mag, &neg)) {
                    f->x22 = 1;
                    return;
                }
                if (m == 0xFE && f_sign(a)) { /* sin is odd, cos even */
                    neg = !neg;
                }
                st.fsw &= ~(uint32_t)FC2; /* in range */
                st_set(s, 0, norm_round(neg, BIAS, mag, 64));
            }
            break;
        case 2:
        case 3:
            if (reg <= 3) { /* fcmov */
                bool hit = rflags_cond(f, reg) == (esc == 2);
                if (e0 || ei) {
                    underflow();
                    st_set(s, 0, f_indef());
                } else if (hit) {
                    st_set(s, 0, b);
                }
            } else if (esc == 2) { /* fucompp */
                F b1 = st_get(s, 1);
                if (e0 || st_empty(s, 1)) {
                    underflow();
                    set_cc(s, 3);
                } else {
                    set_cc(s, f_cmp(a, b1, true));
                }
                st_pop(s);
                pop = true;
            } else if (m == 0xE2) { /* fnclex */
                st.fsw &= ~(0x7F | FE_ES | FB);
            } else if (m == 0xE3) { /* fninit */
                x87_fninit(s);
            } else { /* fucomi, fcomi */
                uint32_t r = 3;
                if (e0 || ei) {
                    underflow();
                } else {
                    r = f_cmp(a, b, reg == 5);
                }
                set_rflags_cmp(f, r);
            }
            break;
        case 4:                          /* DC */
        case 6:                          /* DE */
            if (esc == 6 && m == 0xD9) { /* fcompp */
                F b1 = st_get(s, 1);
                if (e0 || st_empty(s, 1)) {
                    underflow();
                    set_cc(s, 3);
                } else {
                    set_cc(s, f_cmp(a, b1, false));
                }
                st_pop(s);
                pop = true;
                break;
            }
            if (e0 || ei) {
                underflow();
                st_set(s, rm, f_indef());
            } else {
                st_set(s, rm, arith(reg >= 4 ? reg ^ 1 : reg, b, a));
            }
            pop = esc == 6;
            break;
        case 5:             /* DD */
            if (reg == 0) { /* ffree */
                st.tags &= ~(1u << st_phys(s, rm));
            } else if (reg == 2 || reg == 3) { /* fst, fstp st(i) */
                if (e0) {
                    underflow();
                    a = f_indef();
                }
                st_set(s, rm, a);
                pop = reg == 3;
            } else { /* fucom, fucomp */
                if (e0 || ei) {
                    underflow();
                    set_cc(s, 3);
                } else {
                    set_cc(s, f_cmp(a, b, true));
                }
                pop = reg == 5;
            }
            break;
        default:             /* DF */
            if (m == 0xE0) { /* fnstsw ax */
                f->x[16] = st.fsw | st.top << 11;
            } else { /* fucomip, fcomip */
                uint32_t r = 3;
                if (e0 || ei) {
                    underflow();
                } else {
                    r = f_cmp(a, b, reg == 5);
                }
                set_rflags_cmp(f, r);
                pop = true;
            }
            break;
        }
    }
    if (pop) {
        st_pop(s);
    }
    if (!control) {
        st.fsw = (st.fsw & (c1_kept ? ~0u : ~(uint32_t)FC1)) | xfl;
    }
    if (store) {
        f->x[16] = out;
        f->x[17] = out_hi;
        f->x23 = st.top | st.tags << 8 | (uint64_t)st.fsw << 16;
        return;
    }
    c->fp_top = (uint8_t)st.top;
    c->fp_tags = (uint8_t)st.tags;
    c->fsw = (uint16_t)st.fsw;
    if (!control) {
        c->fop = op & 0x7ff;
        c->fip = f->x23;
        c->fcs = c->sel[1];
        if (mem) {
            c->fdp = f->x24;
            c->fds = c->sel[op >> X87_SEG_SHIFT & 7];
        }
    }
}
