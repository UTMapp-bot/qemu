/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Every instruction that RCG has a gadget for, over many operands. Prints a
 * hash of the results of each case: see rcg-test.h.
 */

#include "rcg-test.h"

/* How a case gets its operands: see rcg-gen.py's tests. */
enum rcg_kind { INT, BRANCH, F64, F64_DYN, F32, F32_DYN, MEM, PROGRAM };

struct rcg_case {
    const char *name;
    const void *code;
    enum rcg_kind kind;
};

#ifndef RCG_CASES
#define RCG_CASES "rcg-insns.h"
#endif
#include RCG_CASES

#define NV(i) rcg_values[(i) % RCG_NB_VALUES]

static uint64_t boxed(uint32_t f)
{
    return 0xffffffff00000000ull | f;
}

/* Hashes the memory that cases access. */
static uint64_t hash_memory(uint64_t h)
{
    uint64_t *p = (uint64_t *)rcg_mem;

    for (int i = 0; i < 2 * PAGE / 8; i++) {
        h = rcg_mix(h, p[i]);
    }
    return h;
}

static void fill_memory(void)
{
    uint64_t *p = (uint64_t *)rcg_mem;

    for (int i = 0; i < 2 * PAGE / 8; i++) {
        p[i] = i * 0x9e3779b97f4a7c15ull;
    }
}

/*
 * Pairs of floating-point values: any, normal ones, and singles that are not
 * boxed. Each runs with every flag clear, with NX set, as after the first
 * inexact operation, and with frm at each value if the case uses it.
 */
static uint64_t run_fp(uint64_t h, struct rcg_state *s,
                       const struct rcg_case *c)
{
    bool dyn = c->kind == F64_DYN || c->kind == F32_DYN;
    bool single = c->kind == F32 || c->kind == F32_DYN;

    for (int fcsr = 0; fcsr < (dyn ? 0x100 : 2); fcsr += fcsr & 1 ? 31 : 1) {
        for (int set = 0; set < 2 + single; set++) {
            for (int i = 0; i < RCG_NB_VALUES; i++) {
                for (int j = 0; j < RCG_NB_VALUES; j++) {
                    int k = (i * 5 + j * 3 + 1) % RCG_NB_VALUES;
                    const uint64_t *d = set ? rcg_f64n : rcg_f64;
                    const uint32_t *f = set ? rcg_f32n : rcg_f32;

                    s->f[11] = single ? boxed(f[i]) : d[i];
                    s->f[12] = single ? boxed(f[j]) : d[j];
                    s->f[13] = single ? boxed(f[k]) : d[k];
                    if (set == 2) {
                        /* One of them, or more, is not. */
                        s->f[11 + j % 3] ^= 1ull << (32 + i * 2);
                        s->f[11 + i % 3] ^= 1ull << (63 - j);
                    }
                    s->x[11] = NV(i) + (set ? j : 0);
                    s->fcsr = fcsr;
                    h = rcg_step(h, s, c->code);
                }
            }
        }
    }
    return h;
}

static uint64_t run_case(const struct rcg_case *c)
{
    uint64_t h = RCG_HASH_INIT;
    struct rcg_state s;

    rcg_state_init(&s);
    s.x[13] = RCG_PAGES + 2048;
    /* FS, from Dirty to Initial, and mseccfg.MLPE */
    s.x[31] = 2 << 13;
    s.x[30] = 1 << 10;
    fill_memory();

    switch (c->kind) {
    case INT:
        for (int i = 0; i < RCG_NB_VALUES; i++) {
            for (int j = 0; j < RCG_NB_VALUES; j++) {
                s.x[11] = NV(i);
                s.x[12] = NV(j);
                h = rcg_step(h, &s, c->code);
            }
        }
        break;
    case BRANCH:
        /* More than once, so that jumps are linked, and predicted. */
        for (int i = 0; i < 4 * RCG_NB_VALUES; i++) {
            s.x[11] = NV(i / 4);
            s.x[12] = NV(i / 4 * 7 + (i & 1));
            h = rcg_step(h, &s, c->code);
            s.x[12] = s.x[11];
            h = rcg_step(h, &s, c->code);
        }
        break;
    case MEM:
        for (int i = 0; i < 32; i++) {
            s.x[11] = NV(i);
            s.f[11] = NV(i + 3);
            s.x[13] = RCG_PAGES + 1024 + i;
            h = rcg_step(h, &s, c->code);
        }
        /* From one page into the next */
        for (int i = 0; i < 16; i++) {
            s.x[13] = RCG_PAGES + PAGE - 8 + i;
            h = rcg_step(h, &s, c->code);
            s.x[13] = RCG_PAGES + PAGE - 2047 - 8 + i;
            h = rcg_step(h, &s, c->code);
        }
        h = hash_memory(h);
        break;
    case PROGRAM:
        for (int i = 0; i < 2 * RCG_NB_VALUES; i++) {
            for (int j = 10; j < 20; j++) {
                if (j != 13) {
                    s.x[j] = NV(i * j + j);
                }
            }
            for (int j = 10; j < 14; j++) {
                s.f[j] = i & 1 ? rcg_f64n[(i * j) % RCG_NB_VALUES]
                               : boxed(rcg_f32n[(i * j) % RCG_NB_VALUES]);
            }
            s.fcsr = i >> 1 & 1;
            h = rcg_step(h, &s, c->code);
        }
        h = hash_memory(h);
        break;
    default:
        h = run_fp(h, &s, c);
        break;
    }
    return h;
}

int main(void)
{
#ifdef RCG_RANDOM
    rcg_randomize();
#endif
    for (int i = 0; i < sizeof(rcg_case_cases) / sizeof(rcg_case_cases[0]);
         i++) {
        ml_printf("%lx %s\n", run_case(&rcg_case_cases[i]),
                  rcg_case_cases[i].name);
    }
    return 0;
}
