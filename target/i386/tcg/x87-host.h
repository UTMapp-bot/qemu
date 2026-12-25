/*
 * x87 operations on the host's FPU and integer unit
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Each function returns false when the operands or the rounding are not a
 * common case; the caller then uses SoftFloat. Otherwise the result is bit
 * for bit that of SoftFloat, and *inexact tells whether it was rounded.
 * None of the cases here raises any other exception.
 */

#ifndef I386_TCG_X87_HOST_H
#define I386_TCG_X87_HOST_H

#include <math.h>
#include "fpu/softfloat.h"

#define X87_EXP_BIAS    16383
#define X87_INT_BIT     (1ULL << 63)

typedef enum X87HostOp {
    X87_HOST_ADD,
    X87_HOST_SUB,
    X87_HOST_MUL,
    X87_HOST_DIV,
    X87_HOST_SQRT,
} X87HostOp;

/* Not a zero, denormal, infinity, NaN or invalid encoding */
static inline bool x87_is_normal(floatx80 a)
{
    return (a.low & X87_INT_BIT) && (a.high & 0x7fff) != 0x7fff &&
           (a.high & 0x7fff) != 0;
}

/*
 * Convert an operand which is a zero, or a number with an exponent of at most
 * +-max_exp and none of the bits in low_mask set.
 */
static inline bool x87_to_double(floatx80 a, int max_exp, uint64_t low_mask,
                                 double *out)
{
    uint64_t sign = (uint64_t)(a.high >> 15) << 63;
    int exp = (a.high & 0x7fff) - X87_EXP_BIAS;
    uint64_t bits;

    if ((a.low & X87_INT_BIT) && !(a.low & low_mask) &&
        exp >= -max_exp && exp <= max_exp) {
        bits = sign | (uint64_t)(exp + 1023) << 52 |
               ((a.low & ~X87_INT_BIT) >> 11);
    } else if (floatx80_is_zero(a)) {
        bits = sign;
    } else {
        return false;
    }
    memcpy(out, &bits, sizeof(bits));
    return true;
}

/* Convert a zero or a normal number */
static inline floatx80 x87_from_double(double d)
{
    uint64_t bits;
    uint16_t sign;

    memcpy(&bits, &d, sizeof(bits));
    sign = bits >> 63 << 15;
    if (!(bits << 1)) {
        return make_floatx80(sign, 0);
    }
    return make_floatx80(sign | (((bits >> 52) & 0x7ff) - 1023 + X87_EXP_BIAS),
                         X87_INT_BIT | bits << 11);
}

/*
 * Arithmetic with a precision of 53 or 24 bits, rounded to nearest. b is not
 * used for the square root.
 *
 * Operands must fit into the precision. Their exponents are limited such that
 * neither the result nor the rounding error can overflow or underflow, which
 * leaves the error exact. With 24 bits the operation is still done in double
 * precision: a double has more than twice the bits, therefore rounding a
 * second time gives the same as rounding once.
 */
static inline bool x87_host_arith(X87HostOp op, floatx80 a, floatx80 b,
                                  floatx80 *res, bool *inexact,
                                  float_status *st)
{
    bool single;
    int max_exp;
    uint64_t low_mask;
    double da, db = 0, r, err;

    switch (get_floatx80_rounding_precision(st)) {
    case floatx80_precision_s:
        single = true;
        max_exp = 60;
        low_mask = MAKE_64BIT_MASK(0, 40);
        break;
    case floatx80_precision_d:
        single = false;
        max_exp = 400;
        low_mask = MAKE_64BIT_MASK(0, 11);
        break;
    default:
        return false;
    }
    if (get_float_rounding_mode(st) != float_round_nearest_even ||
        !x87_to_double(a, max_exp, low_mask, &da) ||
        (op != X87_HOST_SQRT && !x87_to_double(b, max_exp, low_mask, &db))) {
        return false;
    }

    switch (op) {
    case X87_HOST_SUB:
        db = -db;
        /* fall through */
    case X87_HOST_ADD:
        {
            /* The error of a sum, by Knuth's TwoSum */
            double bb;

            r = da + db;
            bb = r - da;
            err = (da - (r - bb)) + (db - bb);
        }
        break;
    case X87_HOST_MUL:
        r = da * db;
        err = fma(da, db, -r);
        break;
    case X87_HOST_DIV:
        if (db == 0) {
            return false;
        }
        r = da / db;
        err = fma(r, db, -da);
        break;
    case X87_HOST_SQRT:
        if (signbit(da)) {
            return false;
        }
        r = sqrt(da);
        err = fma(r, r, -da);
        break;
    default:
        g_assert_not_reached();
    }

    *inexact = err != 0;
    if (single) {
        double rs = (float)r;

        *inexact |= rs != r;
        r = rs;
    }
    *res = x87_from_double(r);
    return true;
}

/* FLD m32fp */
static inline bool x87_host_from_f32(uint32_t v, floatx80 *res)
{
    uint16_t sign = v >> 31 << 15;
    int exp = extract32(v, 23, 8);
    uint64_t frac = extract32(v, 0, 23);

    if (exp != 0 && exp != 0xff) {
        *res = make_floatx80(sign | (exp - 127 + X87_EXP_BIAS),
                             X87_INT_BIT | frac << 40);
        return true;
    } else if (!(v << 1)) {
        *res = make_floatx80(sign, 0);
        return true;
    }
    return false;
}

/* FLD m64fp */
static inline bool x87_host_from_f64(uint64_t v, floatx80 *res)
{
    uint16_t sign = v >> 63 << 15;
    int exp = extract64(v, 52, 11);
    uint64_t frac = extract64(v, 0, 52);

    if (exp != 0 && exp != 0x7ff) {
        *res = make_floatx80(sign | (exp - 1023 + X87_EXP_BIAS),
                             X87_INT_BIT | frac << 11);
        return true;
    } else if (!(v << 1)) {
        *res = make_floatx80(sign, 0);
        return true;
    }
    return false;
}

/*
 * FST m32fp and m64fp: let the host round the significand, an integer, and
 * scale the result through its exponent. The limits keep the result, which
 * can be rounded up to the next power of two, a normal number.
 */
static inline bool x87_host_to_f32(floatx80 a, uint32_t *res, bool *inexact,
                                   float_status *st)
{
    int exp = (a.high & 0x7fff) - X87_EXP_BIAS;
    uint32_t sign = (uint32_t)(a.high >> 15) << 31;
    uint32_t bits;
    float f;

    if (floatx80_is_zero(a)) {
        *res = sign;
        *inexact = false;
        return true;
    }
    if (!(a.low & X87_INT_BIT) || exp < -126 || exp > 126 ||
        get_float_rounding_mode(st) != float_round_nearest_even) {
        return false;
    }
    f = a.low;
    memcpy(&bits, &f, sizeof(bits));
    *res = sign | (bits + ((uint32_t)(exp - 63) << 23));
    *inexact = a.low & MAKE_64BIT_MASK(0, 40);
    return true;
}

static inline bool x87_host_to_f64(floatx80 a, uint64_t *res, bool *inexact,
                                   float_status *st)
{
    int exp = (a.high & 0x7fff) - X87_EXP_BIAS;
    uint64_t sign = (uint64_t)(a.high >> 15) << 63;
    uint64_t bits;
    double d;

    if (floatx80_is_zero(a)) {
        *res = sign;
        *inexact = false;
        return true;
    }
    if (!(a.low & X87_INT_BIT) || exp < -1022 || exp > 1022 ||
        get_float_rounding_mode(st) != float_round_nearest_even) {
        return false;
    }
    d = a.low;
    memcpy(&bits, &d, sizeof(bits));
    *res = sign | (bits + ((uint64_t)(exp - 63) << 52));
    *inexact = a.low & MAKE_64BIT_MASK(0, 11);
    return true;
}

/*
 * FIST and FISTP: round to an integer of the given number of bits. Out of
 * range is not a common case.
 */
static inline bool x87_host_to_int(floatx80 a, int bits, FloatRoundMode mode,
                                   int64_t *res, bool *inexact)
{
    uint64_t limit = 1ULL << (bits - 1);
    int exp = (a.high & 0x7fff) - X87_EXP_BIAS;
    bool sign = a.high >> 15;
    uint64_t val, rem;

    if (floatx80_is_zero(a)) {
        *res = 0;
        *inexact = false;
        return true;
    }
    if (!x87_is_normal(a) || exp > 62) {
        return false;
    }

    /* The integer part, and the fraction as a multiple of 2^-64 */
    if (exp >= 0) {
        val = a.low >> (63 - exp);
        rem = a.low << exp << 1;
    } else {
        val = 0;
        /* anything below one half is the same for the rounding */
        rem = exp == -1 ? a.low : 1;
    }

    switch (mode) {
    case float_round_nearest_even:
        val += rem > X87_INT_BIT || (rem == X87_INT_BIT && (val & 1));
        break;
    case float_round_down:
        val += sign && rem;
        break;
    case float_round_up:
        val += !sign && rem;
        break;
    case float_round_to_zero:
        break;
    default:
        return false;
    }
    if (val > limit || (val == limit && !sign)) {
        return false;
    }
    *res = sign ? -val : val;
    *inexact = rem != 0;
    return true;
}

#endif
