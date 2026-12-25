/*
 * ATI R300 vertex shader instruction encoding
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_DISPLAY_R300_PVS_H
#define HW_DISPLAY_R300_PVS_H

#define PVS_TEMPS                   32
#define PVS_ALT_TEMPS               20

/* first dword: opcode and destination */
#define PVS_DST_OPCODE(d)           ((d) & 0x3f)
#define PVS_DST_MATH                (1u << 6)
#define PVS_DST_MACRO               (1u << 7)
#define PVS_DST_TYPE(d)             (((d) >> 8) & 0xf)
#define PVS_DST_OFFSET(d)           (((d) >> 13) & 0x7f)
#define PVS_DST_WE(d, i)            (((d) >> (20 + (i))) & 1)
#define PVS_DST_VE_SAT              (1u << 24)
#define PVS_DST_ME_SAT              (1u << 25)
#define PVS_DST_PRED                (1u << 26)
#define PVS_DST_DUAL                (1u << 28)
#define PVS_DST_ADDR_SEL(d)         (((d) >> 29) & 3)
#define PVS_DST_ADDR_MODE(d)        (((d) >> 31) | ((((d) >> 12) & 1) << 1))

enum { PVS_DST_TEMP, PVS_DST_A0, PVS_DST_OUT, PVS_DST_OUT_REPL_X, PVS_DST_ALT };

/* source operands */
#define PVS_SRC_TYPE(s)             ((s) & 3)
#define PVS_SRC_ABS                 (1u << 3)
#define PVS_SRC_OFFSET(s)           (((s) >> 5) & 0xff)
#define PVS_SRC_SWIZZLE(s, i)       (((s) >> (13 + 3 * (i))) & 7)
#define PVS_SRC_NEGATE(s, i)        (((s) >> (25 + (i))) & 1)
#define PVS_SRC_ADDR_SEL(s)         (((s) >> 29) & 3)
#define PVS_SRC_ADDR_MODE(s)        ((((s) >> 4) & 1) | (((s) >> 31) << 1))
#define PVS_ADDR_A0                 1
#define PVS_ADDR_LOOP               2

enum { PVS_SRC_TEMP, PVS_SRC_INPUT, PVS_SRC_CONST, PVS_SRC_ALT };

/* the third source of a dual instruction is a math instruction */
#define PVS_DUAL_OPCODE(s)          ((((s) >> 21) & 0xf) | (((s) & 4) << 2))
#define PVS_DUAL_DST(s)             (((s) >> 19) & 3)
#define PVS_DUAL_COMP(s)            (((s) >> 27) & 3)

static inline bool pvs_is_dual(uint32_t d0)
{
    return (d0 & PVS_DST_DUAL) && !(d0 & (PVS_DST_MATH | PVS_DST_MACRO));
}

/* flow control */
enum { PVS_FC_NOP, PVS_FC_JUMP, PVS_FC_LOOP, PVS_FC_JSR };
#define PVS_FC_ACT(a)               ((a) & 0xff)
#define PVS_FC_TARGET(a)            (((a) >> 8) & 0xff)    /* or loop count */
#define PVS_FC_LAST(a)              (((a) >> 16) & 0xff)
#define PVS_FC_RETURN(a)            (((a) >> 24) & 0xff)

enum {
    VE_NO_OP, VE_DOT_PRODUCT, VE_MULTIPLY, VE_ADD, VE_MULTIPLY_ADD,
    VE_DISTANCE_VECTOR, VE_FRACTION, VE_MAXIMUM, VE_MINIMUM,
    VE_SET_GREATER_THAN_EQUAL, VE_SET_LESS_THAN, VE_MULTIPLYX2_ADD,
    VE_MULTIPLY_CLAMP, VE_FLT2FIX_DX, VE_FLT2FIX_DX_RND,
};

enum {
    ME_NO_OP, ME_EXP_BASE2_DX, ME_LOG_BASE2_DX, ME_EXP_BASEE_FF,
    ME_LIGHT_COEFF_DX, ME_POWER_FUNC_FF, ME_RECIP_DX, ME_RECIP_FF,
    ME_RECIP_SQRT_DX, ME_RECIP_SQRT_FF, ME_MULTIPLY, ME_EXP_BASE2_FULL_DX,
    ME_LOG_BASE2_FULL_DX, ME_POWER_FUNC_FF_CLAMP_B,
    ME_POWER_FUNC_FF_CLAMP_B1, ME_POWER_FUNC_FF_CLAMP_01, ME_SIN, ME_COS,
};

#endif
