/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Every instruction that RCG has a gadget for, over awkward values.
 *
 * RCG runs an instruction under TCTI as one gadget, where TCG runs a TCG op
 * at a time; it must give exactly what TCG gives. The cases come from
 * target/m68k/rcg-gen.py. Each runs alone, with what its kind
 * says in its registers, and after it all registers, the condition codes and
 * the memory that it can reach are hashed. So are the address and the state of
 * an access that faults: the accesses are at each byte around the end of a
 * page, with the next one mapped, read-only and absent.
 *
 * Some of the runs are in supervisor mode, and some trace each instruction. Each
 * case also runs where the page of its code ends, in it or right after it.
 *
 * rcg-diff.sh runs the test with RCG and without, and compares the hashes.
 */

#include "rcg-cases.h"

/* The stack of the runs in supervisor mode, which exceptions use too */
static uint32_t stack[256];

static void set_super(void)
{
    rcg_in.sr |= SR_SUPER;
    rcg_in.reg[REG_A(7)] = (uint32_t)&stack[192];
}

/* What is on that stack beside the frame of the exception */
static void add_stack(struct rcg_sum *sum)
{
    static const uint8_t sizes[] = { [0] = 8, [2] = 12, [7] = 60 };
    uint32_t frame = rcg_out.reg[REG_A(7)];
    uint32_t at = frame - (uint32_t)stack;

    if ((rcg_out.sr & 0x2000) && at < sizeof(stack) - 64) {
        at += sizes[*(uint16_t *)(frame + 6) >> 12];
        rcg_add(sum, &stack[at / 4], sizeof(stack) - at);
    }
}

static struct rcg_sum *trace_sum;

/* Adds the state after a traced instruction, and goes on with the next. */
static bool step(void)
{
    if (rcg_out.vector != RCG_VECTOR_TRACE) {
        return false;
    }
    rcg_add(trace_sum, &rcg_out, sizeof(rcg_out));
    return true;
}

static void run(struct rcg_sum *sum)
{
    trace_sum = sum;
    rcg_run();
    rcg_mask_flags();
    add_stack(sum);
    rcg_out.pc -= rcg_in.pc;
    rcg_add(sum, &rcg_out, sizeof(rcg_out));
}

/*
 * The case at the end of a page of code, with the next one absent, so that
 * nothing may be read there that does not belong to an instruction before it.
 */
static void run_at_end(const struct rcg_case *c, struct rcg_sum *sum)
{
    int size = c->end - c->code;
    uint16_t *page_end = (uint16_t *)&rcg_mem[2][PAGE];
    uint32_t pc = rcg_in.pc;

    rcg_map(2, 1, MAP_NONE);
    for (int beyond = 0; beyond < size && beyond < 4; beyond++) {
        /* All of the TBs there go with this. */
        for (int i = 0; i < size; i++) {
            page_end[i + beyond - size] = c->code[i];
        }
        rcg_in.pc = RCG_EA(2) + PAGE - 2 * (size - beyond);
        run(sum);
    }
    rcg_in.pc = pc;
}

static void run_values(const struct rcg_case *c, struct rcg_sum *sum)
{
    int more = c->kind == RCG_BRANCH ? 3 : 1;

    for (int x = 0; x < 16; x++) {
        for (int y = 0; y < 16; y += more) {
            for (int s = 0; s < 4; s++) {
                rcg_in.reg[1] = value(x);
                rcg_in.reg[2] = value(y);
                rcg_in.reg[3] = value((x * 3 + y + s) & 15);
                rcg_in.reg[REG_A(2)] = value((x + s) & 15);
                rcg_in.reg[REG_A(3)] = value((y * 5 + x) & 15);
                rcg_in.sr = SR_USER | (uint8_t)(0x1f150a00 >> (8 * s));
                rcg_in.reg[REG_A(7)] = RCG_EA(0) + 0x800;
                if (y == 6) {
                    rcg_in.sr |= SR_TRACE;
                }
                if (y == 6 || y == 9) {
                    set_super();
                }
                run(sum);
            }
        }
    }
}

static void run_memory(const struct rcg_case *c, struct rcg_sum *sum)
{
    /* What could leave no stack for an exception, or run into the test */
    bool wild = c->kind == RCG_WILD;
    bool user = wild || contains(c->text, "unlk") ||
                contains(c->text, "link.l") || contains(c->text, "%a7");
    static const uint8_t maps[][2] = {
        { MAP_WRITE, MAP_WRITE }, { MAP_READ, MAP_WRITE },
        { MAP_NONE, MAP_WRITE }, { MAP_WRITE, MAP_READ },
        { MAP_WRITE, MAP_NONE }, { MAP_NONE, MAP_NONE },
    };
    static const int32_t index[][2] = {
        { 0, 0 }, { 0x7f0004, 2 }, { -8, 0x1ffff },
    };

    for (int m = 0; m < ARRAY_SIZE(maps); m++) {
        rcg_map(0, 1, maps[m][0]);
        rcg_map(1, 1, maps[m][1]);
        for (int i = 0; i < 66; i++) {
            uint32_t *near[2] = { (uint32_t *)&rcg_mem[0][PAGE - 96],
                                  (uint32_t *)&rcg_mem[1][PAGE - 96] };
            int ofs = i % 33 * (i > 33 ? 3 : 1);

            for (int k = 0; k < 40; k++) {
                near[0][k] = (0x91234567 + k * 0x01030507) ^ value(k & 15);
                near[1][k] = (0x89abcdef - k * 0x03050709) ^ value(k & 7);
            }
            for (int k = 1; k < 4; k++) {
                rcg_in.reg[k] = value((i + k * 5) & 15);
            }
            rcg_in.reg[4] = index[i % 3][0];
            rcg_in.reg[5] = index[i % 3][1];
            rcg_in.reg[REG_A(0)] = RCG_EA(0) + PAGE + 6 - ofs;
            rcg_in.reg[REG_A(1)] = RCG_EA(1) + PAGE + 7 - (ofs * 7 & 31);
            rcg_in.reg[REG_A(2)] = value(i & 15);
            rcg_in.reg[REG_A(3)] = 0x80000010;
            rcg_in.reg[REG_A(6)] = rcg_in.reg[REG_A(1)];
            rcg_in.reg[REG_A(7)] = rcg_in.reg[REG_A(0)];
            rcg_in.sr = SR_USER | (i & 0x1f);
            if (i % 5 == 4 && !user) {
                for (int k = 160; k < 256; k++) {
                    stack[k] = 0x5a000000 + k;
                }
                set_super();
            }
            if (i % 4 == 2 && !wild) {
                rcg_in.sr |= SR_TRACE;
            }
            run(sum);
            rcg_add(sum, near[0], 160);
            rcg_add(sum, near[1], 160);
        }
    }
}

int test_main(void)
{
#ifdef RCG_RANDOM
    rcg_randomize();
#endif
    rcg_mmu_init();
    rcg_fixup = step;
    for (int i = 0; i < 16; i++) {
        rcg_in.reg[i] = 0x01010101 * i;
    }
    for (int i = 0; i < NB_CASES; i++) {
        const struct rcg_case *c = &rcg_cases[i];
        struct rcg_sum sum = { 0x811c9dc5, 0 };

        rcg_in.pc = (uint32_t)c->code;
        rcg_in.reg[REG_A(7)] = RCG_EA(0) + 0x800;
        if (c->kind >= RCG_MEM) {
            run_memory(c, &sum);
        } else {
            run_values(c, &sum);
        }
        if (c->kind < RCG_JUMP) {
            run_at_end(c, &sum);
        }
        ml_printf("%s %x %x\n", c->text, sum.a, sum.b);
    }
    rcg_exit(0);
}
