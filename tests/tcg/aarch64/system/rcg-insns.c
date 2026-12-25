/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Every instruction that computes, and every form of load and store, over
 * values that are awkward for some of them.
 *
 * The test does not know what there is a gadget for, nor what an instruction
 * should do. It goes through all encodings, with a few registers as operands,
 * and prints a hash of what each group of them left in the registers, the
 * flags, FPSR and memory, or of the exception, for rcg-diff.sh to compare. If
 * that finds a difference, compile it with RCG_FROM and RCG_TO, the first and
 * last encoding of the group, for a hash of each instruction, and with
 * RCG_VERBOSE to see the registers too.
 */

#include "rcg-test.h"

#ifndef RCG_FROM
#define RCG_FROM 0
#define RCG_TO 0xffffffffu
#define GROUP_BITS 17
#else
#define GROUP_BITS 0
#endif

/*
 * Without RCG_FULL, which takes minutes, this uses only some of the inputs, and
 * other ones for each encoding.
 */
#ifdef RCG_FULL
#define STEP 1
#else
#define STEP 29
#endif

/* The registers that the encodings have in their fields. */
#define RD 2
#define RN 0

static struct rcg_state in, out;

/*
 * Memory for loads and stores: the base is in its middle, and there is room
 * for the largest offset.
 */
#define MEM_SIZE (192 * 1024)
#define MEM_BASE (64 * 1024)
#define WINDOW 512
static uint8_t mem[MEM_SIZE] __attribute__((aligned(PAGE)));

static uint64_t hash;
static uint32_t group;
static unsigned nb_run, nb_valid;

static void end_group(void)
{
    if (nb_run) {
        ml_printf("%x %d %d %lx\n", group, nb_run, nb_valid, hash);
    }
    hash = RCG_HASH_INIT;
    nb_run = nb_valid = 0;
}

static uint64_t pick(int i)
{
    return rcg_values[i % RCG_NB_VALUES];
}

/* The inputs of an integer instruction. */
static void integer_inputs(int k)
{
    static const uint8_t pairs[][2] = {
        /* As they are, and swapped, and both the same. */
        { 0, 5 }, { 5, 0 }, { 7, 11 }, { 3, 3 },
    };

    for (int i = 0; i < 30; i++) {
        in.x[i] = pick(i * 5 + k);
    }
    in.x[0] = pick(k + pairs[k / 16 % 4][0]);
    in.x[1] = pick(k * (k / 64 * 2 + 1) + pairs[k / 16 % 4][1]);
    in.x[2] = pick(k / 4);
    in.x[3] = pick(k / 3);
    in.nzcv = (uint64_t)(k * 7 % 16) << 28;
    in.fpsr = 0;
    in.fpcr = 0;
}

/* The inputs of a vector or floating-point instruction. */
static void vector_inputs(int k)
{
    /* Rounding modes, FZ and DN, for one in eight. */
    static const uint32_t fpcrs[] = {
        1 << 22, 2 << 22, 3 << 22, 1 << 24, 1 << 25, 3 << 24, 7 << 22, 0,
    };

    for (int i = 0; i < 32; i++) {
        /* V0 and V1 take every pair of values. */
        int j = i == 0 ? k : i == 1 ? k / 16 : k * 3 + i * 5;

        for (int h = 0; h < 2; h++) {
            switch ((k / 256 + (i > 1 ? i : 0)) % 3) {
            case 0:
                in.v[i][h] = rcg_f64[(j + h) % RCG_NB_VALUES];
                break;
            case 1:
                in.v[i][h] = rcg_f32[(j + h * 2) % RCG_NB_VALUES] |
                             (uint64_t)rcg_f32[(j + h * 2 + 1) %
                                               RCG_NB_VALUES] << 32;
                break;
            case 2:
                in.v[i][h] = rcg_values[(j + h) % RCG_NB_VALUES];
                break;
            }
        }
    }
    /* Shift counts by a register, and numbers that fit an integer. */
    if (k % 5 == 4) {
        in.v[1][0] = 0x80ff01fe07f80940ull + k * 0x0101010101010101ull;
        in.v[1][1] = 0xffffffffffffff80ull ^ k;
    }
    /*
     * Gadgets take a shortcut if FPCR is 0 and FPSR.IXC is set, so that is to
     * be so for all pairs, which come twice.
     */
    in.fpsr = (k ^ k / 768) & 1 ? 0x10 : k & 2 ? 0 : 0x0800009f;
    in.fpcr = k % 16 == 7 ? fpcrs[k / 16 % 8] : 0;
}

static void run_insn(uint32_t insn, int at, int nb, void (*inputs)(int))
{
    uint64_t h = RCG_HASH_INIT;

    nb_run++;
    for (int k = (insn >> 10) % STEP; k < nb + STEP - 1; k += STEP) {
        inputs(k);
        rcg_run_at(at, &in, &out);
        h = rcg_hash_state(h, &out);
#ifdef RCG_VERBOSE
        ml_printf("%x k %d x0 %lx x1 %lx x2 %lx x3 %lx nzcv %lx fpsr %lx "
                  "fpcr %lx\n   v0 %lx.%lx v1 %lx.%lx v2 %lx.%lx v3 %lx.%lx\n",
                  insn, k, in.x[0], in.x[1], in.x[2], in.x[3], in.nzcv, in.fpsr,
                  in.fpcr, in.v[0][1], in.v[0][0], in.v[1][1], in.v[1][0],
                  in.v[2][1], in.v[2][0], in.v[3][1], in.v[3][0]);
        ml_printf("-> esr %lx x2 %lx nzcv %lx fpsr %lx v2 %lx.%lx\n", rcg_esr,
                  out.x[2], out.nzcv, out.fpsr, out.v[2][1], out.v[2][0]);
#endif
        if (rcg_esr) {
            break;
        }
    }
    nb_valid += !rcg_esr;
    hash = rcg_mix(hash, h);
}

/*
 * Runs the encodings from first to last, those that step makes. The code of
 * many is written at once, as every write to it drops all translated code in
 * the page.
 */
#define BATCH 1024

static void run_batch(const uint32_t *insns, int nb, int (*inputs)(uint32_t),
                      void (*set_inputs)(int))
{
    for (int i = 0; i < nb; i++) {
        rcg_code[i * 2] = insns[i];
        rcg_code[i * 2 + 1] = rcg_branch_to(&rcg_code[i * 2 + 1], rcg_leave);
    }
    rcg_sync_code(0, nb * 2);
    for (int i = 0; i < nb; i++) {
        if (insns[i] >> GROUP_BITS != group) {
            end_group();
            group = insns[i] >> GROUP_BITS;
        }
        run_insn(insns[i], i * 2, inputs(insns[i]), set_inputs);
    }
}

static uint32_t batch[BATCH];
static int nb_batch;

static void add(uint32_t insn, int (*inputs)(uint32_t),
                void (*set_inputs)(int))
{
    if (insn && insn >= RCG_FROM && insn <= RCG_TO) {
        batch[nb_batch++] = insn;
    }
    if (nb_batch == BATCH || !insn) {
        run_batch(batch, nb_batch, inputs, set_inputs);
        nb_batch = 0;
    }
}

/* How many of the inputs to use: fewer for what is only another register. */
static int nb_integer(uint32_t insn)
{
    int rm = insn >> 16 & 31;

    if ((insn >> 26 & 7) == 4) {
        /* Immediates. */
        return 6;
    }
    return rm == 1 ? 256 : 24;
}

static int nb_vector(uint32_t insn)
{
    int rm = insn >> 16 & 31;

    if ((insn & 0x1f000000) == 0x1f000000) {
        /* Two of the three operands of FMADD take all pairs. */
        return rm == 1 && (insn >> 10 & 31) == 3 ? 1536 : 5;
    }
    return rm == 1 || (insn >> 10 & 1) == 0 ? 1536 : 11;
}

static void data_processing(void)
{
    for (uint32_t op = 0; op < 1u << 22; op++) {
        uint32_t insn = op << 10 | RN << 5 | RD;
        uint32_t group4 = insn >> 25 & 15;

        if ((group4 & 14) == 8) {
            /* Immediates: not all of ADD's, MOVZ's and ADR's. */
            unsigned kind = insn >> 23 & 7;

            if ((kind < 4 || kind == 5) && (insn >> 10 & 0x3f) != 0x15 &&
                (insn >> 10 & 0xfff) != 0 && (insn >> 10 & 0xfff) != 0xfff) {
                continue;
            }
            add(insn, nb_integer, integer_inputs);
            /* CMP, CMN and TST, and what writes to SP. */
            add(insn | 31, nb_integer, integer_inputs);
        } else if ((group4 & 7) == 5) {
            add(insn, nb_integer, integer_inputs);
            add(insn | 31, nb_integer, integer_inputs);
            if ((insn >> 16 & 31) == 31) {
                /* CSET and the like. */
                add(insn | 31 << 5, nb_integer, integer_inputs);
            }
        }
    }
    add(0, nb_integer, integer_inputs);
    end_group();
    for (uint32_t op = 0; op < 1u << 22; op++) {
        uint32_t insn = op << 10 | RN << 5 | RD;

        if ((insn >> 25 & 7) != 7) {
            continue;
        }
        add(insn, nb_vector, vector_inputs);
        if ((insn & 0xff200000) == 0x1e200000) {
            /* The register written is part of the opcode of FCMP and FCCMP. */
            for (int i = 0; i < 4; i++) {
                add((insn & ~31) | i << 3, nb_vector, vector_inputs);
            }
        }
    }
    add(0, nb_vector, vector_inputs);
    end_group();
}

/*
 * Loads and stores, one at a time, as they need the memory to be as it was.
 * The base is X0 (or SP), and an index X1 or X5.
 */
static void memory_insn(uint32_t insn, unsigned offset, int misalign)
{
    static const int64_t index[] = { 40, 24, 0xffffffffull, -24 };
    uint8_t *base = mem + MEM_BASE + misalign;
    uint64_t h = RCG_HASH_INIT;

    nb_run++;
    for (int k = 0; k < 4; k++) {
        vector_inputs(k * 5);
        integer_inputs(k * 37);
        in.x[0] = (uintptr_t)base;
        in.x[1] = index[k];
        in.sp = (uintptr_t)base + 64;
        rcg_fill((uintptr_t)base - WINDOW, 2 * WINDOW, k * 31 + insn);
        if (offset >= WINDOW / 2) {
            rcg_fill((uintptr_t)base + offset, 64, insn);
        }
        rcg_run_at(0, &in, &out);
        h = rcg_hash_state(h, &out);
        for (int i = -WINDOW; i < WINDOW; i += 8) {
            h = rcg_mix(h, *(uint64_t *)(base + i));
        }
        if (offset >= WINDOW / 2) {
            for (int i = 0; i < 64; i += 8) {
                h = rcg_mix(h, *(uint64_t *)(base + offset + i));
            }
        }
        h = rcg_mix(h, rcg_esr ? rcg_far : 0);
#ifdef RCG_VERBOSE
        ml_printf("%x k %d+%d esr %lx far %lx x2 %lx x3 %lx x0 %lx v2 %lx.%lx "
                  "%lx\n", insn, k, misalign, rcg_esr, rcg_far, out.x[2],
                  out.x[3], out.x[0], out.v[2][1], out.v[2][0], h);
#endif
    }
    nb_valid += !rcg_esr;
    hash = rcg_mix(hash, h);
}

static void loads_and_stores(void)
{
    for (uint32_t op = 0; op < 1u << 22; op++) {
        uint32_t insn = op << 10 | RN << 5 | RD;
        unsigned offset = 0, size = insn >> 30, rm = insn >> 16 & 31;

        if ((insn >> 25 & 5) != 4 || insn < RCG_FROM || insn > RCG_TO) {
            continue;
        }
        if ((insn >> 24 & 0x3b) == 0x18) {
            /* Literals are for literals(). */
            continue;
        } else if ((insn >> 24 & 0x3b) == 0x39) {
            /* Unsigned offsets of 12 bits. */
            offset = insn >> 10 & 0xfff;
            if (offset > 2 && offset != 0x123 && offset != 0xfff) {
                continue;
            }
            if ((insn >> 26 & 1) && (insn >> 23 & 1)) {
                size = 4;
            }
            offset <<= size;
        } else if ((insn >> 24 & 0x3b) == 0x19) {
            /*
             * LDAPUR and STLUR, with offsets as below. The rest are the memory
             * copy instructions, and those of tags.
             */
            unsigned imm9 = insn >> 12 & 0x1ff;

            if ((insn >> 21 & 1) || (insn >> 10 & 3) ||
                (imm9 > 2 && imm9 != 0x1ff && imm9 != 0x0f8)) {
                continue;
            }
        } else if ((insn >> 27 & 7) == 5) {
            /* Pairs: RT2 is 3 or 2, and not every offset. */
            unsigned rt2 = insn >> 10 & 31, imm7 = insn >> 15 & 127;

            if ((rt2 != 3 && rt2 != 31) ||
                (imm7 > 1 && imm7 != 0x7f && imm7 != 0x33)) {
                continue;
            }
        } else if ((insn >> 24 & 0x3b) == 0x38) {
            unsigned imm9 = insn >> 12 & 0x1ff;

            /* Offsets of 9 bits, or an index: X1, X2, X5 or none. */
            if (insn >> 21 & 1 ? rm != 1 && rm != 31
                               : imm9 > 2 && imm9 != 0x1ff && imm9 != 0x0f8 &&
                                 imm9 != 0x155) {
                continue;
            }
        } else if (rm != 1 && rm != 31 && rm != 0 && rm != 3) {
            /* Exclusives and vector structures. */
            continue;
        }
        if (insn >> GROUP_BITS != group) {
            end_group();
            group = insn >> GROUP_BITS;
        }
        rcg_code[0] = insn;
        rcg_code[1] = rcg_branch_to(&rcg_code[1], rcg_leave);
        rcg_sync_code(0, 2);
        memory_insn(insn, offset, 0);
        memory_insn(insn, offset, 3);
        memory_insn(insn, offset, 8);
        /* The same with SP as the base. */
        rcg_code[0] = insn | 31 << 5;
        rcg_sync_code(0, 1);
        memory_insn(insn | 31 << 5, offset, 0);
    }
    end_group();
}

/* Loads from the code, before and after them. */
static void literals(void)
{
    const int at = 64;

    for (uint32_t op = 0; op < 8; op++) {
        for (int offset = -32; offset <= 32; offset += 64) {
            uint32_t insn = 0x18000000 | (op & 3) << 30 | (op >> 2) << 26 |
                            (offset & 0x7ffff) << 5 | RD;

            if (insn < RCG_FROM || insn > RCG_TO) {
                continue;
            }
            for (int i = 0; i < 2 * at; i++) {
                rcg_code[i] = 0x9e3779b9u * (i + 1) | 0x80000000;
            }
            rcg_code[at] = insn;
            rcg_code[at + 1] = rcg_branch_to(&rcg_code[at + 1], rcg_leave);
            rcg_sync_code(0, 2 * at);
            integer_inputs(0);
            in.sp = (uintptr_t)mem + MEM_BASE;
            rcg_run_at(at, &in, &out);
            ml_printf("literal %x %lx\n", insn,
                      rcg_hash_state(RCG_HASH_INIT, &out));
        }
    }
}

/*
 * Exclusive stores: after the load that they need, after one of another
 * address, and after the memory has changed.
 */
static void exclusives(void)
{
    static const uint32_t between[] = {
        0xd503201f,     /* nop */
        0x91004000,     /* add x0, x0, #16 */
        0xf9000001,     /* str x1, [x0] */
        0xd503305f,     /* clrex */
    };

    for (uint32_t op = 0; op < 16; op++) {
        uint32_t size = op / 4, ordered = (op & 1) << 15;

        for (int i = 0; i < 4; i++) {
            /* LDXR X2, [X0]; ADD X3, X2, #1; STXR W4, X3, [X0]; LDR X5 */
            uint32_t code[] = {
                0x085f7c02 | size << 30 | ordered, 0x91000443, between[i],
                0x08047c03 | size << 30 | (op & 2) << 14, 0xf9400005,
            };

            if (code[0] < RCG_FROM || code[0] > RCG_TO) {
                continue;
            }
            for (int j = 0; j < 5; j++) {
                rcg_code[j] = code[j];
            }
            rcg_code[5] = rcg_branch_to(&rcg_code[5], rcg_leave);
            rcg_sync_code(0, 6);
            memory_insn(code[0], 0, 0);
            memory_insn(code[0], 0, 4);
            ml_printf("exclusive %x %d %lx\n", code[0], i, hash);
            hash = RCG_HASH_INIT;
            nb_run = 0;
        }
    }
}

int main(void)
{
#ifdef RCG_RANDOM
    rcg_randomize();
#endif
    rcg_init();
    end_group();
    for (int i = 0; i < 32; i++) {
        in.v[i][0] = rcg_values[i % 16];
    }
    in.sp = (uintptr_t)mem + MEM_BASE;
    data_processing();
    loads_and_stores();
    literals();
    exclusives();
    return 0;
}
