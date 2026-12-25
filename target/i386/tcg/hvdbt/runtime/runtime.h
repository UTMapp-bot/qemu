/*
 * hvdbt: helpers for translated code
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * These run at EL0 as a part of the translated instruction that calls them,
 * with its rights.  They may use the program's own pages at HVDBT_WINDOW and
 * constants, but never access guest memory: an exception in a helper would
 * find the registers somewhere else.
 */
#ifndef HVDBT_RUNTIME_H
#define HVDBT_RUNTIME_H

#include "../abi.h"

/* What stubs.S saves, and the way to pass operands and results */
typedef struct HelperFrame {
    uint64_t x[18];             /* x0 to x17 */
    uint64_t x22, x23, x24, lr;
    uint64_t pf, af;            /* R_PF, R_AF */
    uint64_t nzcv;
    uint64_t unused;
} HelperFrame;

#define NZCV_N  (1ULL << 31)
#define NZCV_Z  (1ULL << 30)
#define NZCV_C  (1ULL << 29)    /* CF, inverted */
#define NZCV_V  (1ULL << 28)

void helper_shift(HelperFrame *f);
void helper_double_shift(HelperFrame *f);
void helper_div(HelperFrame *f);
void helper_string_compare(HelperFrame *f);
void helper_x87(HelperFrame *f);

/*
 * Divides hi:lo by d, for hi < d and d with its top bit set or not.  The
 * method is algorithm D of Knuth with two digits of 32 bits.
 */
static inline uint64_t div_128_by_64(uint64_t hi, uint64_t lo, uint64_t d,
                                     uint64_t *rem)
{
    int shift = __builtin_clzll(d);
    uint64_t digits[2], q[2], d1, d0;

    d <<= shift;
    hi = shift ? hi << shift | lo >> (64 - shift) : hi;
    lo <<= shift;
    d1 = d >> 32;
    d0 = (uint32_t)d;
    digits[0] = lo >> 32;
    digits[1] = (uint32_t)lo;
    for (int i = 0; i < 2; i++) {
        uint64_t r;

        q[i] = hi / d1;
        r = hi - q[i] * d1;
        while (q[i] >> 32 || q[i] * d0 > (r << 32 | digits[i])) {
            q[i]--;
            r += d1;
            if (r >> 32) {
                break;
            }
        }
        hi = (hi << 32 | digits[i]) - q[i] * d;
    }
    *rem = hi >> shift;
    return q[0] << 32 | q[1];
}

#endif
