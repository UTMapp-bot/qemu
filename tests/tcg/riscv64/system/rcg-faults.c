/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Every load and store that RCG has a gadget for, and neighbors that one gadget
 * may do both of, at each byte across the end of a page and at the start of the
 * next, which is absent or, for a store, read-only. At the fault of a single
 * instruction, the registers must be those from before it, and the first page
 * unchanged. After mapping the page, the result must be that without the
 * fault. Also prints a hash of the faults and the results of each case: see
 * rcg-test.h.
 */

#include "rcg-test.h"

struct rcg_case {
    const char *name;
    const void *code;
    int size;
    bool store;
    /* One instruction, before which nothing must have changed at a fault */
    bool single;
};

#include "rcg-faults.h"

static struct rcg_state in, want, out;
static uint8_t before[2 * PAGE], after[2 * PAGE];
static bool wrong;
/* What the hook is to see: the registers, or if NULL anything, for the hash */
static const struct rcg_state *expected;
static uint64_t at_fault_hash;

static bool same(const void *a, const void *b, int n)
{
    const uint8_t *p = a, *q = b;

    for (int i = 0; i < n; i++) {
        if (p[i] != q[i]) {
            return false;
        }
    }
    return true;
}

static void set(void *a, const void *b, int n)
{
    uint8_t *p = a;
    const uint8_t *q = b;

    for (int i = 0; i < n; i++) {
        p[i] = q ? q[i] : i * 0x3b + (i >> 8);
    }
}

/* Whether two states are the same, but for ra. */
static bool same_state(const struct rcg_state *a, const struct rcg_state *b)
{
    return same(&a->x[2], &b->x[2], sizeof(*a) - 16);
}

static bool hook(const struct rcg_state *at_fault)
{
    if (!expected) {
        at_fault_hash = rcg_hash_state(at_fault_hash, at_fault);
        at_fault_hash = rcg_hash(at_fault_hash, &rcg_mem[PAGE - 32], 64);
    } else if (!same_state(at_fault, expected) ||
               !same(&rcg_mem[PAGE - 16], &before[PAGE - 16], 32)) {
        wrong = true;
    }
    rcg_map(1, PTE_RWUAD);
    /* One fault is all there may be. */
    return rcg_count == 1;
}

static bool run_case(const struct rcg_case *c)
{
    uint64_t h = RCG_HASH_INIT;

    rcg_state_init(&in);
    in.x[11] = 0x0123456789abcdef;
    in.f[11] = 0xfedcba9876543210;
    in.x[14] = 0;
    expected = c->single ? &in : NULL;
    at_fault_hash = 0;

    for (int from = PAGE - c->size + 1; from <= PAGE; from++) {
        in.x[13] = RCG_PAGES + from;

        set(rcg_mem, before, 2 * PAGE);
        rcg_fault_hook = NULL;
        rcg_count = 0;
        rcg_map(1, PTE_RWUAD);
        rcg_run(&in, &want, c->code);
        if (rcg_count) {
            /* This CPU has no misaligned accesses. */
            h = rcg_mix(rcg_mix(h, rcg_cause), rcg_tval);
            continue;
        }
        set(after, rcg_mem, 2 * PAGE);

        rcg_fault_hook = hook;
        for (int readonly = 0; readonly <= c->store; readonly++) {
            set(rcg_mem, before, 2 * PAGE);
            rcg_count = 0;
            wrong = false;
            rcg_map(1, readonly ? PTE_RWUAD & ~PTE_W : 0);
            rcg_run(&in, &out, c->code);
            if (wrong || rcg_count != (c->single || rcg_count) ||
                (c->single && rcg_epc != (uintptr_t)c->code) ||
                !same_state(&out, &want) || !same(rcg_mem, after, 2 * PAGE)) {
                ml_printf("FAIL %s from %d read-only %d: %d faults, epc %lx\n",
                          c->name, from, readonly, (int)rcg_count, rcg_epc);
                return false;
            }
            h = rcg_mix(rcg_hash_state(h, &out), at_fault_hash);
        }
    }
    ml_printf("%lx %s\n", h, c->name);
    return true;
}

int main(void)
{
    bool ok = true;

    set(before, NULL, 2 * PAGE);
    for (int i = 0; i < sizeof(rcg_case_cases) / sizeof(rcg_case_cases[0]);
         i++) {
        ok &= run_case(&rcg_case_cases[i]);
    }
    return !ok;
}
