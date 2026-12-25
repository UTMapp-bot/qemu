/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * What the tests of RCG's gadgets share between the targets: the values that
 * operands take, and hashes of what the instructions leave. A test includes
 * this from its rcg-test.h; see docs/devel/tcg-rcg.rst.
 */

#ifndef RCG_COMMON_H
#define RCG_COMMON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* rcg-random fills the tables of values itself: see rcg_randomize(). */
#ifdef RCG_RANDOM
#define RCG_VALUES static
#else
#define RCG_VALUES static const
#endif

/* The values every operand is tested with: the edges of each width. */
RCG_VALUES uint64_t rcg_values[] = {
    0, 1, 0x7f, 0x80, 0xff, 0x7fff, 0x8000, 0xffff,
    0x7fffffff, 0x80000000, 0xffffffff,
    0x7fffffffffffffff, 0x8000000000000000, 0xffffffffffffffff,
    0x0123456789abcdef, 0xfedcba9876543210,
};
#define RCG_NB_VALUES (sizeof(rcg_values) / sizeof(rcg_values[0]))

/*
 * What a case with floating-point values takes for each of rcg_values, by its
 * place there: values whose sums and products stay
 * normal, and the edges, the largest and smallest normals, denormals,
 * zeros, infinities and NaNs, quiet and signaling. The value just below 1,
 * times the smallest normal, rounds up to the smallest normal and raises
 * UE; the last, squared, is near the smallest normal.
 */
RCG_VALUES uint64_t rcg_f64[] = {
    0x3ff0000000000000ull,  /* 1 */
    0xbff8000000000000ull,  /* -1.5 */
    0x400921fb54442d18ull,  /* pi */
    0x3fb999999999999aull,  /* 0.1 */
    0x7fefffffffffffffull,  /* the largest */
    0x0010000000000000ull,  /* the smallest normal */
    0x000fffffffffffffull,  /* the largest denormal */
    0x8000000000000001ull,  /* minus the smallest denormal */
    0x0000000000000000ull,  /* 0 */
    0x8000000000000000ull,  /* -0 */
    0x7ff0000000000000ull,  /* infinity */
    0xfff0000000000000ull,  /* minus infinity */
    0x7ff8000000000000ull,  /* a quiet NaN */
    0xfff4000000000000ull,  /* a signaling NaN */
    0x3fefffffffffffffull,  /* 1 - 2^-53 */
    0x2010000000000000ull,  /* 2^-510 */
};

RCG_VALUES uint32_t rcg_f32[] = {
    0x3f800000, 0xbfc00000, 0x40490fdb, 0x3dcccccd,
    0x7f7fffff, 0x00800000, 0x007fffff, 0x80000001,
    0x00000000, 0x80000000, 0x7f800000, 0xff800000,
    0x7fc00000, 0xffa00000,
    0x3f7fffff,             /* 1 - 2^-24 */
    0x20800000,             /* 2^-62 */
};

/*
 * Normal values only, for the fast paths of gadgets: nearly every pair
 * gives a normal result, and the largest and smallest normals make some
 * overflow or underflow.
 */
RCG_VALUES uint64_t rcg_f64n[] = {
    0x3ff0000000000000ull,  /* 1 */
    0xbff8000000000000ull,  /* -1.5 */
    0x400921fb54442d18ull,  /* pi */
    0x3fb999999999999aull,  /* 0.1 */
    0x4202a05f20000000ull,  /* 1e10 */
    0xbeff75104d551d69ull,  /* -3e-5 */
    0x4000000000000000ull,  /* 2 */
    0x3fe8000000000000ull,  /* 0.75 */
    0x3fefffffffffffffull,  /* 1 - 2^-53 */
    0x401c000000000000ull,  /* 7 */
    0x0010000000000000ull,  /* the smallest normal */
    0x3bc79ca10c924223ull,  /* 1e-20 */
    0x54b249ad2594c37dull,  /* 1e100 */
    0x7fefffffffffffffull,  /* the largest */
    0x20b0000000000000ull,  /* 2^-500 */
    0x44dfde9f10a8d361ull,  /* 6.02e23 */
};

RCG_VALUES uint32_t rcg_f32n[] = {
    0x3f800000, 0xbfc00000, 0x40490fdb, 0x3dcccccd,
    0x49742400,             /* 1e6 */
    0xb7fba882,             /* -3e-5 */
    0x40000000, 0x3f400000,
    0x3f7fffff,             /* 1 - 2^-24 */
    0x40e00000,
    0x00800000,             /* the smallest normal */
    0x358637bd,             /* 1e-6 */
    0x4640e6b6,             /* 12345.678 */
    0x7f7fffff,             /* the largest */
    0x21800000,             /* 2^-60 */
    0x4912f900,             /* 602000 */
};

_Static_assert(sizeof(rcg_f64) / sizeof(rcg_f64[0]) == RCG_NB_VALUES &&
               sizeof(rcg_f32) / sizeof(rcg_f32[0]) == RCG_NB_VALUES &&
               sizeof(rcg_f64n) / sizeof(rcg_f64n[0]) == RCG_NB_VALUES &&
               sizeof(rcg_f32n) / sizeof(rcg_f32n[0]) == RCG_NB_VALUES,
               "a floating-point value for each value");

#ifdef RCG_RANDOM
static uint64_t rcg_random(void)
{
    static uint64_t x = RCG_RANDOM;

    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    return x * 0x2545f4914f6cdd1dull;
}

/*
 * Random values in place of the edges. Integers have a random number of
 * leading zeros or ones, so that every width sees carries, borrows and small
 * shift counts. Floating-point values have random significands, and exponents
 * close enough for sums to round and cancel, but for one in eight, which is
 * any bits.
 */
static void rcg_randomize(void)
{
    for (int i = 0; i < RCG_NB_VALUES; i++) {
        uint64_t r = rcg_random(), f = rcg_random();

        rcg_values[i] = (int64_t)rcg_random() >> (r & 63);
        if (r & 64) {
            rcg_values[i] = rcg_random() >> (r & 63);
        }
        rcg_f64[i] = f;
        rcg_f32[i] = f >> 32;
        if (r >> 7 & 7) {
            rcg_f64[i] = (f & 0x800fffffffffffffull) |
                         (0x3f0 + (r >> 10 & 31)) << 52;
            rcg_f32[i] = (f >> 32 & 0x807fffff) | (0x70 + (r >> 10 & 31)) << 23;
        }
        /* These keep every sum and product normal. */
        rcg_f64n[i] = (f & 0x800fffffffffffffull) |
                      (0x3f8 + (r >> 15 & 15)) << 52;
        rcg_f32n[i] = (f >> 32 & 0x807fffff) | (0x78 + (r >> 15 & 15)) << 23;
    }
}
#endif

/* v's place in rcg_values, or for another value one picked from its bits. */
static inline int rcg_value_index(uint64_t v)
{
    for (int i = 0; i < RCG_NB_VALUES; i++) {
        if (rcg_values[i] == v) {
            return i;
        }
    }
    return (v ^ v >> 29) % RCG_NB_VALUES;
}

static inline uint8_t *rcg_bytes(uint64_t addr)
{
    return (uint8_t *)(uintptr_t)addr;
}

/* Stores v at addr, the low byte first. */
static inline void rcg_store64(uint64_t addr, uint64_t v)
{
    for (int i = 0; i < 8; i++) {
        rcg_bytes(addr)[i] = v >> (i * 8);
    }
}

/* Fills n bytes at addr with a pattern that marks each byte. */
static inline void rcg_fill(uint64_t addr, int n, uint8_t seed)
{
    for (int i = 0; i < n; i++) {
        rcg_bytes(addr)[i] = seed + i * 0x3b;
    }
}

/* FNV-1a, 64-bit. */
#define RCG_HASH_INIT 0xcbf29ce484222325ull

static inline uint64_t rcg_hash(uint64_t h, const void *p, size_t n)
{
    const uint8_t *b = p;

    for (size_t i = 0; i < n; i++) {
        h = (h ^ b[i]) * 0x100000001b3ull;
    }
    return h;
}

#endif /* RCG_COMMON_H */
