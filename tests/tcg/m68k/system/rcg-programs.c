/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Random programs of the instructions of rcg-insns.c, so that each runs after
 * others in a TB, which leave the condition codes in all their states and
 * whose registers it reads. An access that faults is let through after the
 * fault and started again. After each program the registers and the memory are
 * hashed, and at each fault the registers and the address.
 *
 * rcg-diff.sh runs the test with RCG and without, and compares the hashes.
 */

#define RCG_RANDOM 0x9e3779b97f4a7c15ull
#include "rcg-cases.h"

#define NB_PROGRAMS     16384
#define NB_INSNS        14
#define INSN_TRAP       0x4e40

static struct rcg_sum sum;
static int nb_faults;

/*
 * Whether the instruction needs condition codes that it has not set itself,
 * when it starts again: TCG's ops have changed them by then if a store
 * faults, and so does the address register of some.
 */
static bool cannot_restart(uint16_t insn)
{
    switch (insn >> 12) {
    case 0:
        /* Bit operations, but not BTST, which does not store */
        return ((insn & 0x100) || (insn & 0xf00) == 0x800) && (insn & 0xc0);
    case 4:
        /* NEGX */
        return !(insn & 0xf00);
    case 9:
    case 13:
        /* SUBX and ADDX */
        return (insn & 0x130) == 0x100 && (insn & 0xc0) != 0xc0;
    default:
        return false;
    }
}

static bool fixup(void)
{
    uint32_t pair = (rcg_out.fault - RCG_EA(0)) >> 16;
    uint32_t page = (rcg_out.fault >> 12) & 15;

    rcg_mask_flags();
    rcg_add(&sum, &rcg_out, sizeof(rcg_out));
    nb_faults++;
    if (pair > 1 || page != 1 || cannot_restart(*(uint16_t *)rcg_out.pc)) {
        return false;
    }
    rcg_map(pair, page, MAP_WRITE);
    return true;
}

/* Puts the instructions of a case at @to and returns what is after them. */
static uint16_t *copy_case(uint16_t *to)
{
    const struct rcg_case *c;

    do {
        c = &rcg_cases[(uint32_t)rcg_random() % NB_CASES];
        /* Most of the branches differ only in the state that they see. */
    } while (c->kind >= RCG_JUMP || c->kind == RCG_ALONE ||
             (c->kind == RCG_BRANCH && (rcg_random() & 3)));
    for (const uint16_t *p = c->code; p != c->end; p++) {
        *to++ = *p;
    }
    return to;
}

int test_main(void)
{
    /* A new place for each program, or its TBs would never be new. */
    static uint16_t code[1 << 20];
    uint16_t *at = code;

    rcg_mmu_init();
    rcg_fixup = fixup;
    for (int i = 0; i < NB_PROGRAMS; i++) {
        uint16_t *start = at;
        uint32_t ends = 0;

        rcg_randomize();
        for (int k = 0; k < NB_INSNS; k++) {
            at = copy_case(at);
        }
        *at++ = INSN_TRAP;
        sum = (struct rcg_sum) { 0x811c9dc5, 0 };
        for (int run = 0; run < 4; run++) {
            uint64_t r = rcg_random();

            rcg_map(0, 1, r % 3);
            rcg_map(1, 1, (r >> 8) % 3);
            for (int k = 0; k < 16; k++) {
                rcg_in.reg[k] = value((r >> k) & 15) + (run == 3 ? k : 0);
            }
            rcg_in.reg[4] = (r >> 16 & 15) - 8;
            rcg_in.reg[5] = (r >> 20 & 15) - 8;
            rcg_in.reg[REG_A(0)] = RCG_EA(0) + PAGE - (r >> 24 & 63) + 16;
            rcg_in.reg[REG_A(1)] = RCG_EA(1) + PAGE - (r >> 32 & 63) + 16;
            rcg_in.reg[REG_A(6)] = RCG_EA(1) + PAGE - (r >> 40 & 63) + 16;
            rcg_in.reg[REG_A(7)] = RCG_EA(0) + PAGE - (r >> 48 & 63) + 16;
            rcg_in.sr = SR_USER | (r >> 56 & 31);
            rcg_in.pc = (uint32_t)start;
            rcg_run();
            rcg_mask_flags();
            ends += rcg_out.vector == VECTOR_TRAP;
            rcg_add(&sum, &rcg_out, sizeof(rcg_out));
            rcg_add(&sum, &rcg_mem[0][PAGE - 512], 1024);
            rcg_add(&sum, &rcg_mem[1][PAGE - 512], 1024);
        }
        ml_printf("%d %x %x %x %d %d\n", i, (uint32_t)start, sum.a, sum.b,
                  nb_faults, ends);
        if (at > code + ARRAY_SIZE(code) - 1024) {
            at = code;
        }
    }
    rcg_exit(0);
}
