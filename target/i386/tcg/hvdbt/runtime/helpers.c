/*
 * hvdbt: integer and string instructions that are too long to emit
 *
 * Copyright (c) 2026 nfzerox
 *
 * SPDX-License-Identifier: MIT
 */
#include "runtime.h"

static uint64_t mask_of(uint32_t bits)
{
    return bits == 64 ? ~0ULL : (1ULL << bits) - 1;
}

/*
 * Results are in x16, x17 and, as NZCV and values for R_PF and R_AF, in x22 to
 * x24.  The block uses these after a store, which may still fault.
 */
static void return_flags(HelperFrame *f, uint64_t r, uint32_t bits, bool cf,
                         bool of)
{
    f->x22 = (r >> (bits - 1) & 1 ? NZCV_N : 0) | (r ? 0 : NZCV_Z) |
             (cf ? 0 : NZCV_C) | (of ? NZCV_V : 0);
    f->x23 = f->x24 = r;
}

static void keep_flags(HelperFrame *f)
{
    f->x22 = f->nzcv;
    f->x23 = f->pf;
    f->x24 = f->af;
}

/*
 * RCL and RCR with 8 and 16 bits
 * x16: value, x17: count, x22: SH_RCL or SH_RCR | size << 8
 */
void helper_shift(HelperFrame *f)
{
    uint32_t bits = (f->x22 >> 8 & 15) * 8, count = f->x[17] & 31;
    uint64_t mask = mask_of(bits), r = f->x[16] & mask;
    bool left = (f->x22 & 7) == 2, cf = !(f->nzcv & NZCV_C), of, top;

    if (!count) {
        keep_flags(f);
        f->x[16] = r;
        return;
    }
    for (count %= bits + 1; count; count--) {
        bool out = left ? r >> (bits - 1) & 1 : r & 1;

        r = left ? (r << 1 | cf) & mask : r >> 1 | (uint64_t)cf << (bits - 1);
        cf = out;
    }
    top = r >> (bits - 1) & 1;
    of = left ? top ^ cf : top ^ (r >> (bits - 2) & 1);
    f->x22 = (f->nzcv & (NZCV_N | NZCV_Z)) | (cf ? 0 : NZCV_C) |
             (of ? NZCV_V : 0);
    f->x23 = f->pf;
    f->x24 = f->af;
    f->x[16] = r;
}

/* SHLD and SHRD with 16 bits.  x16, x17: operands, x22: count, x23: right */
void helper_double_shift(HelperFrame *f)
{
    bool right = f->x23, cf;
    uint64_t d = f->x[16] & 0xffff, s = f->x[17] & 0xffff, w, r;
    uint32_t count = f->x22 & 31;

    if (!count) {
        keep_flags(f);
        f->x[16] = d;
        return;
    }
    /* More than 16 is undefined: processors shift the operand in again. */
    w = right ? d | s << 16 | d << 32 : d << 32 | s << 16 | d;
    r = (right ? w >> count : w >> (32 - count)) & 0xffff;
    cf = (right ? w >> (count - 1) : w >> (48 - count)) & 1;
    f->x[16] = r;
    return_flags(f, r, 16, cf, (r ^ d) >> 15 & 1);
}

/*
 * DIV and IDIV of 128 by 64 bits.  x17:x16 by x22, x23: signed.  Returns the
 * quotient in x16, the remainder in x17, and 1 in x22 for a #DE.
 */
void helper_div(HelperFrame *f)
{
    uint64_t lo = f->x[16], hi = f->x[17], d = f->x22, q, r;
    bool sign = f->x23, negative = sign && hi >> 63;
    bool different = negative != (sign && d >> 63);

    f->x22 = 1;
    if (negative) {
        lo = -lo;
        hi = ~hi + !lo;
    }
    if (sign && d >> 63) {
        d = -d;
    }
    if (hi >= d) {
        return;
    }
    q = div_128_by_64(hi, lo, d, &r);
    if (sign && q > (1ULL << 63) - !different) {
        return;
    }
    f->x[16] = different ? -q : q;
    f->x[17] = negative ? -r : r;
    f->x22 = 0;
}

/*
 * PCMPISTRI and its relatives.  x16, x17: first operand, x22, x23: second,
 * x24: immediate, bit 8: lengths in RAX and RDX, bit 9: returns a mask, bit
 * 10: 64-bit lengths.  Returns the index or mask in x16 and x17, flags in x22.
 */
void helper_string_compare(HelperFrame *f)
{
    const uint64_t a[2] = { f->x[16], f->x[17] }, b[2] = { f->x22, f->x23 };
    uint32_t imm = f->x24, bits = imm & 1 ? 16 : 8, n = 128 / bits;
    uint32_t la = n, lb = n, result = 0, polarity = imm >> 4 & 3;
    uint32_t shift = 32 - bits;
    int ea[16], eb[16];

    for (int i = n - 1; i >= 0; i--) {
        uint32_t x = a[i * bits / 64] >> (i * bits % 64) << shift;
        uint32_t y = b[i * bits / 64] >> (i * bits % 64) << shift;

        if (!(imm & 0x100)) {
            la = x ? la : i;
            lb = y ? lb : i;
        }
        ea[i] = imm & 2 ? (int32_t)x >> shift : x >> shift;
        eb[i] = imm & 2 ? (int32_t)y >> shift : y >> shift;
    }
    if (imm & 0x100) {
        int64_t ra = imm & 0x400 ? (int64_t)f->x[0] : (int32_t)f->x[0];
        int64_t rb = imm & 0x400 ? (int64_t)f->x[2] : (int32_t)f->x[2];
        uint64_t ua = ra < 0 ? -(uint64_t)ra : ra;
        uint64_t ub = rb < 0 ? -(uint64_t)rb : rb;

        la = ua < n ? ua : n;
        lb = ub < n ? ub : n;
    }
    for (uint32_t j = 0; j < n; j++) {
        bool hit = false;

        switch (imm >> 2 & 3) {
        case 0:                                 /* equal any */
            for (uint32_t i = 0; i < la && j < lb; i++) {
                hit |= ea[i] == eb[j];
            }
            break;
        case 1:                                 /* ranges */
            for (uint32_t i = 0; i + 1 < la && j < lb; i += 2) {
                hit |= ea[i] <= eb[j] && eb[j] <= ea[i + 1];
            }
            break;
        case 2:                                 /* equal each */
            hit = j >= la || j >= lb ? j >= la && j >= lb : ea[j] == eb[j];
            break;
        case 3:                                 /* equal ordered */
            hit = true;
            for (uint32_t i = 0; i < n - j && i < la; i++) {
                hit &= j + i < lb && ea[i] == eb[j + i];
            }
            break;
        }
        result |= (uint32_t)hit << j;
    }
    if (polarity == 1) {
        result ^= (1u << n) - 1;
    } else if (polarity == 3) {
        result ^= (1u << lb) - 1;
    }
    if (!(imm & 0x200)) {
        f->x[16] = !result ? n : imm & 0x40 ? 31 - __builtin_clz(result) :
                                              __builtin_ctz(result);
    } else if (imm & 0x40) {
        f->x[16] = f->x[17] = 0;
        for (uint32_t j = 0; j < n; j++) {
            if (result >> j & 1) {
                f->x[16 + j * bits / 64] |= mask_of(bits) << (j * bits % 64);
            }
        }
    } else {
        f->x[16] = result;
        f->x[17] = 0;
    }
    f->x22 = (lb < n ? NZCV_Z : 0) | (la < n ? NZCV_N : 0) |
             (result ? 0 : NZCV_C) | (result & 1 ? NZCV_V : 0);
    f->x23 = f->x24 = 1;                        /* PF and AF are clear. */
}
