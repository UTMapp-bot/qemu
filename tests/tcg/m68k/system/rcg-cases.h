/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The cases of the tests of RCG's gadgets for m68k, from
 * target/m68k/rcg-gen.py: each is a few instructions.
 */

#ifndef RCG_CASES_H
#define RCG_CASES_H

#include "rcg-test.h"

/* What the operands of a case are; rcg-gen.py uses the names. */
enum rcg_kind {
    RCG_REG,            /* values */
    RCG_ALONE,          /* the same, but not after another instruction */
    RCG_BRANCH,         /* the same, of which it needs no more than a few */
    RCG_MEM,            /* the addresses in memory */
    RCG_JUMP,           /* the same, but not at another place */
    RCG_WILD,           /* the same, and it may go anywhere */
};

struct rcg_case {
    const char *text;
    const uint16_t *code, *end;
    enum rcg_kind kind;
};

#include "rcg-insns.h"

#define NB_CASES ARRAY_SIZE(rcg_cases)

static inline uint32_t value(int i)
{
    /* What has edges of 32 bits, and more words of the others */
    return i < 11 ? rcg_values[i] : i < 13 ? 0x7fff8000 + i :
           rcg_values[i] >> (i & 1 ? 32 : 0);
}

#endif
