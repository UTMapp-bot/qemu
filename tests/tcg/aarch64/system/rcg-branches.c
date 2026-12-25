/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Branches: every condition after each instruction that sets the flags, also
 * where the two can be one gadget, compares with zero and tests of a bit, and
 * branches to registers with a tag in the address, for each of the ways that
 * TCR_ELx.TBI has. Prints hashes, as rcg-insns.c does.
 *
 * TCTI uses other gadgets for branches to translation blocks that it links, so
 * this also runs with -d nochain; and at EL2, whose addresses have one range,
 * with "arg=2" for semihosting.
 */

#include "rcg-test.h"

static struct rcg_state in, out;

#define NOP 0xd503201fu
#define MOVZ_X2(imm) (0xd2800002u | (imm) << 5)

/* Instructions of X0 and X1, or an immediate, that set the flags. */
static const uint32_t setters[] = {
    0x6b01001f,     /* cmp w0, w1 */
    0xeb01001f,     /* cmp x0, x1 */
    0x7101fc1f,     /* cmp w0, #127 */
    0xf101fc1f,     /* cmp x0, #127 */
    0xf140041f,     /* cmp x0, #1, lsl #12 */
    0x3101fc1f,     /* cmn w0, #127 */
    0xb101fc1f,     /* cmn x0, #127 */
    0x2b01001f,     /* cmn w0, w1 */
    0xab01001f,     /* cmn x0, x1 */
    0x6a01001f,     /* tst w0, w1 */
    0xea01001f,     /* tst x0, x1 */
    0x72001c1f,     /* tst w0, #0xff */
    0xf2401c1f,     /* tst x0, #0xff */
    0xf241001f,     /* tst x0, #0x8000000000000000 */
    0x7101fc03,     /* subs w3, w0, #127 */
    0xf101fc03,     /* subs x3, x0, #127 */
    0xf101fc00,     /* subs x0, x0, #127 */
    0xeb010003,     /* subs x3, x0, x1 */
    0x6b01041f,     /* cmp w0, w1, lsl #1 */
    0xeb21601f,     /* cmp x0, x1 (sp form) */
    0xeb21c01f,     /* cmp x0, w1, sxtw */
    0xba010003,     /* adcs x3, x0, x1 */
    0xfa411004,     /* ccmp x0, x1, #4, ne */
    0x1e612000,     /* fcmp d0, d1 */
    NOP,
};

static uint64_t hash;

/*
 * Runs setter, if it is not 0, then a branch of the given kind, taken to its
 * target or not, with nb inputs.
 */
static void run_branch(uint32_t setter, uint32_t branch, int nb)
{
    int i = 0;
    int at;

    if (setter) {
        rcg_code[i++] = setter;
    }
    at = i;
    rcg_code[i++] = branch;
    rcg_code[i++] = MOVZ_X2(1);
    rcg_code[i] = rcg_branch_to(&rcg_code[i], rcg_leave);
    i++;
    rcg_code[i++] = MOVZ_X2(2);
    rcg_code[i] = rcg_branch_to(&rcg_code[i], rcg_leave);
    i++;
    rcg_sync_code(0, i);
    (void)at;
    for (int k = 0; k < nb; k++) {
        in.x[0] = rcg_values[k % 16];
        in.x[1] = rcg_values[k / 16 % 16];
        in.v[0][0] = rcg_f64[k % 16];
        in.v[1][0] = rcg_f64[k / 16 % 16];
        in.nzcv = (uint64_t)((k * 5 + k / 16) % 16) << 28;
        rcg_run_at(0, &in, &out);
        hash = rcg_hash_state(hash, &out);
    }
}

/* The offset of three instructions, in the fields of the branches. */
#define TO_TARGET (3 << 5)

static void conditional(void)
{
    for (int i = 0; i < sizeof(setters) / sizeof(setters[0]); i++) {
        for (int cond = 0; cond < 16; cond++) {
            hash = RCG_HASH_INIT;
            run_branch(setters[i], 0x54000000 | TO_TARGET | cond, 256);
            ml_printf("%x b.%d %lx\n", setters[i], cond, hash);
        }
    }
    for (uint32_t op = 0; op < 4; op++) {
        /* CBZ and CBNZ of W0 and X0, and of ZR. */
        uint32_t insn = 0x34000000 | (op & 1) << 31 | (op & 2) << 23;

        hash = RCG_HASH_INIT;
        run_branch(0, insn | TO_TARGET, 16);
        run_branch(0, insn | TO_TARGET | 31, 1);
        run_branch(0xcb010000, insn | TO_TARGET, 256);
        ml_printf("%x %lx\n", insn, hash);
    }
    for (uint32_t op = 0; op < 2; op++) {
        hash = RCG_HASH_INIT;
        for (uint32_t bit = 0; bit < 64; bit++) {
            run_branch(0, 0x36000000 | (bit & 32) << 26 | op << 24 |
                       (bit & 31) << 19 | TO_TARGET, 16);
        }
        ml_printf("tb%sz %lx\n", op ? "n" : "", hash);
    }
}

/* BR, BLR and RET to X0, whose upper byte is one of the first few tags. */
static void indirect(const char *name, int nb_tags)
{
    static const uint32_t branches[] = {
        0xd61f0000, 0xd63f0000, 0xd65f0000,
    };
    static const uint8_t tags[] = { 0, 0xff, 0x5a, 0x80 };

    for (int i = 0; i < 3; i++) {
        hash = RCG_HASH_INIT;
        rcg_code[0] = branches[i];
        rcg_code[1] = MOVZ_X2(1);
        rcg_code[2] = rcg_branch_to(&rcg_code[2], rcg_leave);
        /* The pc, which must have no tag, and the link register. */
        rcg_code[3] = 0x10000002;               /* adr x2, . */
        rcg_code[4] = 0xaa1e03e3;               /* mov x3, x30 */
        rcg_code[5] = rcg_branch_to(&rcg_code[5], rcg_leave);
        rcg_sync_code(0, 6);
        for (int t = 0; t < nb_tags; t++) {
            in.x[0] = (uintptr_t)&rcg_code[3] | (uint64_t)tags[t] << 56;
            rcg_run_at(0, &in, &out);
            hash = rcg_hash_state(hash, &out);
            hash = rcg_mix(hash, rcg_esr ? rcg_elr : out.x[2]);
            hash = rcg_mix(hash, rcg_esr ? rcg_far : out.x[3]);
        }
        ml_printf("%s %x %lx\n", name, branches[i], hash);
    }
}

int main(void)
{
    uint64_t el, tcr;

    rcg_init();
    asm volatile("mrs %0, CurrentEL" : "=r"(el));
    if (el >> 2 == 2) {
        /* rcg_exception is for EL1, so do not cause any. */
        indirect("el2", 1);
        asm volatile("mrs %0, tcr_el2" : "=r"(tcr));
        asm volatile("msr tcr_el2, %0\n\tisb" : : "r"(tcr | 1 << 20));
        indirect("el2 tbi", 4);
        return 0;
    }
    conditional();
    asm volatile("mrs %0, tcr_el1" : "=r"(tcr));
    for (uint64_t tbi = 0; tbi < 4; tbi++) {
        static const char *const names[] = { "", "tbi0", "tbi1", "tbi" };

        asm volatile("msr tcr_el1, %0\n\tisb" : : "r"(tcr | tbi << 37));
        indirect(names[tbi], 4);
    }
    return 0;
}
