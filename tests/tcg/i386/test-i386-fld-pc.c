/*
 * Test that x87 loads, and other instructions which are not arithmetic, do
 * not round to the precision in the control word.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

/*
 * The compiler does not know about the precision control and could move its own
 * loads, so everything between the two FLDCW is in one asm, and results are
 * compared as memory.
 */
#define WITH_PC(insns)                                                  \
    "fnstcw %[old]\n\t"                                                 \
    "fldcw %[cw]\n\t"                                                   \
    insns "\n\t"                                                        \
    "fldcw %[old]"

#define CHECK_LOAD(insn, var, expected) do {                            \
        uint8_t res[10];                                                \
        __asm__ volatile (WITH_PC(insn " %[mem]\n\tfstpt %[res]")       \
                          : [old] "=m" (old), [res] "=m" (res)          \
                          : [cw] "m" (cw), [mem] "m" (var)              \
                          : "st");                                      \
        if (memcmp(res, expected, sizeof(res))) {                       \
            printf("FAIL: " insn " with control word %x\n", cw);        \
            ret = 1;                                                    \
        }                                                               \
    } while (0)

/* An instruction on ST(0) has the same result as with the full precision */
#define CHECK_UNARY(insn, var) do {                                     \
        uint8_t res[10], full[10];                                      \
        __asm__ volatile ("fldl %[mem]\n\t"                             \
                          insn "\n\tfstpt %[full]\n\t"                  \
                          "fldl %[mem]\n\t"                             \
                          WITH_PC(insn "\n\tfstpt %[res]")              \
                          : [old] "=m" (old), [res] "=m" (res),         \
                            [full] "=m" (full)                          \
                          : [cw] "m" (cw), [mem] "m" (var)              \
                          : "st");                                      \
        if (memcmp(res, full, sizeof(res))) {                           \
            printf("FAIL: " insn " with control word %x\n", cw);        \
            ret = 1;                                                    \
        }                                                               \
    } while (0)

/* The operand in memory is equal to the full value in ST(0) */
#define CHECK_COMPARE(insn, var, expected) do {                         \
        uint16_t sw;                                                    \
        __asm__ volatile (WITH_PC("fldt %[full]\n\t"                    \
                                  insn " %[mem]\n\tfnstsw %[sw]")       \
                          : [old] "=m" (old), [sw] "=&a" (sw)            \
                          : [cw] "m" (cw), [mem] "m" (var),             \
                            [full] "m" (expected)                       \
                          : "st");                                      \
        if ((sw & 0x4500) != 0x4000) {                                  \
            printf("FAIL: " insn " with control word %x\n", cw);        \
            ret = 1;                                                    \
        }                                                               \
    } while (0)

int main(void)
{
    /* precision of 24, 53 and 64 bits; all exceptions masked */
    static const uint16_t cws[] = { 0x007f, 0x027f, 0x037f };
    static const double f64 = 0x1.fffffffffffffp+30;
    static const uint8_t f64_ext[10] = {
        0x00, 0xf8, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x1d, 0x40
    };
    static const double one = 1, large = 16777217.5;
    /* a denormal */
    static const double f64_den = 0x0.fffffffffffffp-1022;
    static const uint8_t f64_den_ext[10] = {
        0x00, 0xf0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x3c
    };
    static const int32_t i32 = 0x7fffffff;
    static const uint8_t i32_ext[10] = {
        0x00, 0x00, 0x00, 0x00, 0xfe, 0xff, 0xff, 0xff, 0x1d, 0x40
    };
    static const int64_t i64 = 0x7fffffffffffffffLL;
    static const uint8_t i64_ext[10] = {
        0xfe, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x3d, 0x40
    };
    /* 999999999999999999 = 0x0de0b6b3a763ffff */
    static const uint8_t bcd[10] = {
        0x99, 0x99, 0x99, 0x99, 0x99, 0x99, 0x99, 0x99, 0x99, 0x00
    };
    static const uint8_t bcd_ext[10] = {
        0xf0, 0xff, 0x3f, 0x76, 0x3a, 0x6b, 0x0b, 0xde, 0x3a, 0x40
    };
    int ret = 0;

    for (int i = 0; i < 3; i++) {
        uint16_t cw = cws[i], old;

        CHECK_LOAD("fldl", f64, f64_ext);
        CHECK_LOAD("fldl", f64_den, f64_den_ext);
        CHECK_LOAD("fildl", i32, i32_ext);
        CHECK_LOAD("fildll", i64, i64_ext);
        CHECK_LOAD("fbld", bcd, bcd_ext);
        CHECK_COMPARE("fcompl", f64, f64_ext);
        CHECK_COMPARE("ficompl", i32, i32_ext);
        CHECK_UNARY("frndint", large);
        CHECK_UNARY("fsin", one);
        CHECK_UNARY("fcos", one);
    }
    return ret;
}
