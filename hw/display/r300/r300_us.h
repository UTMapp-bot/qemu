/*
 * ATI R300 fragment shader (US) instruction encoding
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_DISPLAY_R300_US_H
#define HW_DISPLAY_R300_US_H

/* US_CONFIG */
#define US_NUM_NODES(c)             (((c) & 3) + 1)
#define US_FIRST_NODE_HAS_TEX       (1u << 3)

/* US_TEX_INST_n */
#define US_TEX_SRC(t)               ((t) & 0x1f)
#define US_TEX_DST(t)               (((t) >> 6) & 0x1f)
#define US_TEX_UNIT(t)              (((t) >> 11) & 0xf)
#define US_TEX_OP(t)                (((t) >> 15) & 7)

enum { US_TEX_NOP, US_TEX_LD, US_TEX_KIL, US_TEX_PROJ, US_TEX_BIAS };

/* US_ALU_{RGB,ALPHA}_ADDR_n */
#define US_SRC(a, k)                (((a) >> (6 * (k))) & 0x3f)
#define US_SRC_CONST                0x20
#define US_DST(a)                   (((a) >> 18) & 0x1f)
#define US_RGB_WMASK(a)             (((a) >> 23) & 7)
#define US_RGB_OMASK(a)             (((a) >> 26) & 7)
#define US_RGB_TARGET(a)            (((a) >> 29) & 3)
#define US_ALPHA_WMASK(a)           (((a) >> 23) & 1)
#define US_ALPHA_OMASK(a)           (((a) >> 24) & 1)
#define US_ALPHA_TARGET(a)          (((a) >> 25) & 3)
#define US_ALPHA_OMASK_W(a)         (((a) >> 27) & 1)

/* US_ALU_{RGB,ALPHA}_INST_n */
#define US_ARG_SEL(i, k)            (((i) >> (7 * (k))) & 0x1f)
#define US_ARG_MOD(i, k)            (((i) >> (7 * (k) + 5)) & 3)
#define US_ARG_NEG                  1
#define US_ARG_ABS                  2
#define US_PRESUB(i)                (((i) >> 21) & 3)
#define US_OP(i)                    (((i) >> 23) & 0xf)
#define US_OMOD(i)                  (((i) >> 27) & 7)
#define US_CLAMP(i)                 (((i) >> 30) & 1)

/* RGB operand selects: 0 to 11 are RGB, RRR, GGG, BBB of sources 0 to 2 */
enum {
    US_RGB_ALPHA0 = 12, US_RGB_PRESUB = 15, US_RGB_PRESUB_ALPHA = 19,
    US_RGB_ZERO, US_RGB_ONE, US_RGB_HALF, US_RGB_GBR0, US_RGB_BRG0 = 26,
    US_RGB_ABG0 = 29,
};

/* alpha operand selects: 0 to 8 are R, G, B of sources 0 to 2 */
enum {
    US_A_ALPHA0 = 9, US_A_PRESUB = 12, US_A_PRESUB_ALPHA = 15, US_A_ZERO,
    US_A_ONE,
};

enum {
    US_RGB_MAD, US_RGB_DP3, US_RGB_DP4, US_RGB_D2A, US_RGB_MIN, US_RGB_MAX,
    US_RGB_CND = 7, US_RGB_CMP, US_RGB_FRC, US_RGB_REPL_ALPHA,
};

enum {
    US_A_MAD, US_A_DP, US_A_MIN, US_A_MAX, US_A_CND = 5, US_A_CMP, US_A_FRC,
    US_A_EX2, US_A_LN2, US_A_RCP, US_A_RSQ,
};

#endif
