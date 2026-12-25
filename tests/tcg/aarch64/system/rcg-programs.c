/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Random programs: a few dozen instructions with random registers and
 * immediates, with loads and stores, branches forward, and a loop around
 * them. rcg-insns.c checks each instruction alone; here what counts is that
 * what one leaves is what the next takes, whether either is a gadget or TCG's
 * ops, and that nothing else changes. Prints a hash for every few programs.
 */

#include "rcg-test.h"

#ifndef RCG_SEED
#define RCG_SEED 0x243f6a8885a308d3ull
#endif
#ifndef RCG_PROGRAMS
#define RCG_PROGRAMS 6000
#endif
#ifndef PER_HASH
#define PER_HASH 50
#endif
#define LENGTH 40

static struct rcg_state in, out;

/*
 * X28 and X29 are in the middle of the memory, and only change by the write
 * back of a load or store; X27 is for the index of one, X25 counts the
 * loop, and X30 is the link register.
 */
#define MEM_SIZE 65536
static uint8_t mem[MEM_SIZE] __attribute__((aligned(PAGE)));

static uint64_t seed = RCG_SEED;

static uint64_t rnd(void)
{
    seed ^= seed << 13;
    seed ^= seed >> 7;
    seed ^= seed << 17;
    return seed * 0x2545f4914f6cdd1dull;
}

static void *memset(void *p, int c, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        ((volatile uint8_t *)p)[i] = c;
    }
    return p;
}

/* A register that programs may write. */
static uint32_t reg_d(void)
{
    uint32_t r = rnd() % 26;

    /* Few, so that instructions take each other's results. */
    return r == 25 ? 31 : r < 16 ? r % 8 : r;
}

static uint32_t reg_n(void)
{
    uint32_t r = rnd() % 32;

    return r == 30 ? 1 : r < 24 ? r % 8 : r;
}

static uint32_t reg_v(void)
{
    return rnd() % 6;
}

/* The instructions with their register fields 0; bits that may be anything. */
struct pattern {
    uint32_t insn, bits;
};

/* Of general registers: Rd, Rn, Rm, and Ra for those in the last lines. */
static const struct pattern integer[] = {
    { 0x11000000, 0xe07ffc00 },     /* add, adds, sub and subs, immediate */
    { 0x11000000, 0xe07ffc00 },
    { 0x12000000, 0x6000fc00 },     /* and, orr, eor and ands, immediate */
    { 0x92400000, 0x603f7c00 },
    { 0x52800000, 0x203fffe0 },     /* movz, movk */
    { 0xd2800000, 0x207fffe0 },
    { 0x12800000, 0x001fffe0 },     /* movn */
    { 0x13000000, 0x401f7c00 },     /* sbfm, ubfm */
    { 0x93400000, 0x403ffc00 },
    { 0x33000000, 0x001f7c00 },     /* bfm */
    { 0xb3400000, 0x003ffc00 },
    { 0x13800000, 0x00007c00 },     /* extr */
    { 0x93c00000, 0x0000fc00 },
    { 0x0a000000, 0x60e07c00 },     /* logical, shifted register */
    { 0x8a000000, 0x60e0fc00 },
    { 0x0b000000, 0x60407c00 },     /* add and sub, shifted register */
    { 0x8b000000, 0x6040fc00 },
    { 0x0b000000, 0xe0000000 },
    { 0x6b000000, 0x80000000 },
    { 0x0b200000, 0xe000ec00 },     /* add and sub, extended register */
    { 0x1a000000, 0xe0000000 },     /* adc and its like */
    { 0x1a800000, 0xc000f400 },     /* csel and its like */
    { 0x1ac00800, 0x80000400 },     /* udiv, sdiv */
    { 0x1ac02000, 0x80000c00 },     /* shifts by a register */
    { 0x9b200000, 0x00808000 },     /* maddl, msubl */
    { 0x1b000000, 0x80008000 },     /* madd, msub */
};

/* Of one register, which have opcodes in the place of Rm. */
static const struct pattern integer1[] = {
    { 0x5ac00000, 0x80000400 },     /* rbit, rev16 */
    { 0x5ac00800, 0x80000000 },     /* rev, rev32 */
    { 0xdac00c00, 0 },              /* rev */
    { 0x5ac01000, 0x80000400 },     /* clz, cls */
};

/* Of V registers: Vd, Vn, and Vm. */
static const struct pattern vector[] = {
    { 0x4e208400, 0x20c00000 },     /* add, sub */
    { 0x0e208400, 0x20400000 },
    { 0x4e203400, 0x20c00800 },     /* cmgt, cmhi, cmge, cmhs */
    { 0x4e201c00, 0x60c00000 },     /* logical */
    { 0x4e204400, 0x20c01000 },     /* shifts by a register */
    { 0x4e206400, 0x20400800 },     /* min and max */
    { 0x4e209c00, 0x00400000 },     /* mul */
    { 0x4e200c00, 0x20c00000 },     /* sqadd, uqadd */
    { 0x0e20c000, 0x60400000 },     /* smull, umull */
    { 0x4e001800, 0x40c06000 },     /* uzp, trn, zip */
    { 0x0e000000, 0x40000000 },     /* tbl */
    { 0x6e000000, 0x00007800 },     /* ext */
    { 0x4e20d400, 0x00c00000 },     /* fadd, fsub */
    { 0x6e20dc00, 0x00400000 },     /* fmul */
    { 0x4e20cc00, 0x00c00000 },     /* fmla, fmls */
    { 0x0e20d400, 0x00800000 },
    { 0x4e20e400, 0x20400000 },     /* fcmeq, fcmge */
    { 0x1e200800, 0x00407000 },     /* fmul, fdiv, fadd, fsub and so on */
    { 0x1f000000, 0x00608c00 },     /* fmadd and its like */
    { 0x4f001000, 0x00200800 },     /* by an element: nothing with half */
};

static const struct pattern vector1[] = {
    { 0x4e205800, 0x00000000 },     /* cnt */
    { 0x4e20b800, 0x20c00000 },     /* abs, neg */
    { 0x0e212800, 0x40400000 },     /* xtn */
    { 0x0e214800, 0x60400000 },     /* sqxtn, uqxtn */
    { 0x1e204000, 0x00408000 },     /* fmov, fabs */
    { 0x1e614000, 0x00008000 },     /* fneg, fsqrt */
    { 0x1e22c000, 0 },              /* fcvt */
    { 0x1e624000, 0 },
    { 0x4e21d800, 0x20400000 },     /* scvtf, ucvtf */
    { 0x4ea1b800, 0x20400000 },     /* fcvtzs, fcvtzu */
    { 0x4f000400, 0x00000000 },     /* movi */
    { 0x6f200400, 0x001f1000 },     /* ushr, usra */
    { 0x4f205400, 0x001f0000 },     /* shl */
    { 0x4f40a400 & ~0x400000, 0x20070000 }, /* sshll: sizes B, H and S */
};

static uint32_t from(const struct pattern *p)
{
    return p->insn | ((uint32_t)rnd() & p->bits);
}

#define PICK(table) (&(table)[rnd() % (sizeof(table) / sizeof((table)[0]))])

/* A load or store, as many instructions as it takes; returns how many. */
static int memory_op(uint32_t *code)
{
    uint32_t base = 28 + rnd() % 2, size = rnd() % 4, v = rnd() % 3 == 0;
    uint32_t rt = v ? reg_v() : reg_d(), rt2 = v ? reg_v() + 8 : reg_d();
    uint32_t opc = rnd() % 4;

    if (v) {
        /* Q registers have a size of 0. */
        opc = rnd() % 2 | (size == 0 ? rnd() & 2 : 0);
    } else if (opc > 1 && size == 3) {
        opc = 1;
    } else if (opc == 3 && size == 2) {
        opc = 2;
    }
    switch (rnd() % 6) {
    case 0:
    case 1:
        /* An unsigned offset. */
        code[0] = 0x39000000 | size << 30 | v << 26 | opc << 22 |
                  (rnd() % 24) << 10 | base << 5 | rt;
        return 1;
    case 2:
    {
        /* Offsets of 9 bits: unscaled, post- and pre-indexed. */
        static const uint8_t mode[] = { 0, 1, 3 };

        code[0] = 0x38000000 | size << 30 | v << 26 | opc << 22 |
                  ((rnd() % 64 - 32) & 0x1ff) << 12 | mode[rnd() % 3] << 10 |
                  base << 5 | rt;
        return 1;
    }
    case 3:
    {
        /* An index, of 32 or 64 bits, shifted or not. */
        static const uint8_t option[] = { 2, 3, 6, 7 };

        code[0] = 0x92401c1b | reg_n() % 26 << 5;       /* and x27, xn, #0xff */
        code[1] = 0x38200800 | size << 30 | v << 26 | opc << 22 | 27 << 16 |
                  option[rnd() % 4] << 13 | (rnd() % 2) << 12 | base << 5 | rt;
        return 2;
    }
    default:
    {
        /* Pairs. */
        uint32_t sizes = v ? rnd() % 3 : rnd() % 2 * 2;
        uint32_t load = rnd() % 2;

        if (load && rt == rt2) {
            rt2 = (rt + 1) % 8;
        }
        if (!v && load && rnd() % 4 == 0) {
            /* LDPSW, which has the offset for its mode. */
            sizes = 1;
        }
        code[0] = 0x28000000 | sizes << 30 | v << 26 | (1 + rnd() % 3) << 23 |
                  load << 22 | ((rnd() % 16 - 8) & 0x7f) << 15 | rt2 << 10 |
                  base << 5 | rt;
        return 1;
    }
    }
}

/*
 * Where the branch at each place goes, or 0; and which are branches to X27,
 * which is good only right after the ADR before them.
 */
static int target[LENGTH + 32];
static bool to_x27[LENGTH + 32];

/* A branch at place at over the next n instructions. */
static uint32_t branch_op(int at, int n)
{
    uint32_t offset = n + 1;

    target[at] = at + offset;

    switch (rnd() % 5) {
    case 0:
        return 0x34000000 | (rnd() & 0x81000000) | offset << 5 | reg_n();
    case 1:
        return 0x36000000 | (rnd() & 0x81f80000) | offset << 5 | reg_n();
    case 2:
        /* B or BL */
        return 0x14000000 | (rnd() & 0x80000000) | offset;
    default:
        return 0x54000000 | offset << 5 | rnd() % 16;
    }
}

static int make_program(void)
{
    int n = 0;

    memset(target, 0, sizeof(target));
    memset(to_x27, 0, sizeof(to_x27));
    while (n < LENGTH) {
        uint32_t *code = &rcg_code[n];

        switch (rnd() % 16) {
        case 0 ... 4:
            *code = from(PICK(integer)) | reg_n() << 5 | reg_d();
            if ((*code & 0x1f000000) != 0x11000000 &&
                (*code & 0x1c000000) != 0x10000000) {
                *code |= reg_n() << 16;
            }
            if ((*code & 0x1f000000) == 0x1b000000) {
                *code |= reg_n() << 10;
            }
            if ((*code & 0x1f200000) == 0x0b200000 && (*code >> 10 & 7) > 4) {
                *code &= ~0x1c00;
            }
            n++;
            break;
        case 5:
            *code = from(PICK(integer1)) | reg_n() << 5 | reg_d();
            n++;
            break;
        case 6 ... 8:
            *code = from(PICK(vector)) | reg_v() << 16 | reg_v() << 5 | reg_v();
            n++;
            break;
        case 9:
            *code = from(PICK(vector1)) | reg_v() << 5 | reg_v();
            n++;
            break;
        case 10:
            /* Between general and V registers. */
            *code = (rnd() % 2 ? 0x9e660000 : 0x9e780000) | reg_v() << 5 |
                    reg_d();
            if (rnd() % 2) {
                *code = (rnd() % 2 ? 0x9e670000 : 0x9e620000) | reg_n() << 5 |
                        reg_v();
            }
            n++;
            break;
        case 11 ... 13:
            n += memory_op(code);
            break;
        case 14:
        {
            /* A comparison and a branch, or CCMP and one. */
            static const uint32_t cmp[] = {
                0x6b00001f, 0xeb00001f, 0x6a00001f, 0xea00001f,
                0x7100001f, 0xf100001f, 0xf100101f, 0xb100001f, 0xfa410000,
                0x1e602000,
            };

            code[0] = cmp[rnd() % 10] | reg_n() % 8 << 5;
            if (!(code[0] & 0x10000000)) {
                code[0] |= reg_n() << 16;
            }
            code[1] = branch_op(n + 1, rnd() % 4);
            n += 2;
            break;
        }
        case 15:
            if (rnd() % 4) {
                *code = branch_op(n, rnd() % 6);
                n++;
                break;
            }
            /* ADR X27, then BR, BLR or RET. */
            code[0] = 0x1000001b | (2 + rnd() % 4) << 5;
            code[1] = 0xd61f0360 | (rnd() % 3) << 21;
            target[n] = n + (code[0] >> 5 & 7);
            to_x27[n + 1] = true;
            n += 2;
            break;
        }
    }
    for (int i = 0; i < n; i++) {
        if (target[i] && to_x27[target[i]]) {
            /* Go one further, or not at all. */
            rcg_code[i] = to_x27[i + 1] ? rcg_code[i] + (1 << 5) : 0xd503201f;
        }
    }
    /* What branches near the end go to. */
    for (int i = 0; i < 8; i++) {
        rcg_code[n++] = 0xd503201f;
    }
    /* sub x25, x25, #1; cbnz x25, the start */
    rcg_code[n++] = 0xd1000739;
    rcg_code[n] = 0xb5000019 | ((-n & 0x7ffff) << 5);
    n++;
    rcg_code[n] = rcg_branch_to(&rcg_code[n], rcg_leave);
    return n + 1;
}

static uint64_t run_program(uint64_t hash)
{
    int n = make_program();

    rcg_sync_code(0, n);
    for (int i = 0; i < 30; i++) {
        in.x[i] = rnd() % 4 ? rcg_values[rnd() % RCG_NB_VALUES] : rnd();
    }
    for (int i = 0; i < 32; i++) {
        for (int h = 0; h < 2; h++) {
            in.v[i][h] = rnd() % 4 == 0 ? rnd() :
                         rnd() % 2 ? rcg_f64n[rnd() % RCG_NB_VALUES] :
                         rcg_f32n[rnd() % RCG_NB_VALUES] |
                         (uint64_t)rcg_f32n[rnd() % RCG_NB_VALUES] << 32;
        }
    }
    in.x[25] = 3;
    in.x[28] = (uintptr_t)mem + MEM_SIZE / 2;
    in.x[29] = (uintptr_t)mem + MEM_SIZE / 2 + 256;
    in.sp = in.x[28];
    in.nzcv = rnd() & 0xf0000000;
    in.fpsr = rnd() % 4 ? 0x10 : 0;
    in.fpcr = rnd() % 8 ? 0 : (rnd() % 8) << 22;
    rcg_run_at(0, &in, &out);
    hash = rcg_hash_state(hash, &out);
    hash = rcg_mix(hash, rcg_esr ? rcg_elr : 0);
    for (int i = 0; i < 8192; i += 8) {
        hash = rcg_mix(hash,
                       *(uint64_t *)(mem + MEM_SIZE / 2 - 4096 + i));
    }
    return hash;
}

int main(void)
{
    int finished = 0;

    rcg_init();
    for (int i = 0; i < RCG_PROGRAMS; i += PER_HASH) {
        uint64_t hash = RCG_HASH_INIT;

        for (int j = 0; j < PER_HASH; j++) {
            hash = run_program(hash);
            finished += !rcg_esr;
        }
        ml_printf("%d %lx\n", i, hash);
    }
    /* The rest had an instruction that does not exist. */
    ml_printf("%d of %d ended\n", finished, RCG_PROGRAMS);
    return finished < RCG_PROGRAMS / 4;
}
