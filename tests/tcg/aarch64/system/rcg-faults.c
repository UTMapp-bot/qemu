/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Page faults in the middle of every form of load and store that has a gadget.
 *
 * Each accesses memory at every offset across the boundary between two pages,
 * from wholly below it to wholly above. The page above is first absent, then
 * read-only. At the fault, the instruction must not have done anything: the
 * registers and the memory are as before, but for what a load may already
 * have loaded and the first part of what is stored as more than one access.
 * The test then maps the page, and the instruction runs again. It must end as
 * it does with both pages mapped all along.
 *
 * Prints a hash of the syndromes and addresses of each form's faults, which
 * have to be the same without gadgets: see rcg-diff.sh.
 */

#include "rcg-test.h"

/*
 * Boot.S maps this with a block of 2 MiB, but nothing is there. This test maps
 * it by pages instead.
 */
#define REGION 0x40400000ul
#define BOUNDARY (REGION + 2 * PAGE)
#define WINDOW 128

#define PTE_VALID (3ull | 1ull << 10 | 3ull << 53)
#define PTE_READ_ONLY (1ull << 7)

static uint64_t table[512] __attribute__((aligned(PAGE)));

static struct rcg_state in, out, want;
static uint8_t before[2 * WINDOW], expected[2 * WINDOW];
static uint32_t insn;
static int faults, errors;
static bool is_store, in_parts;
/* What is added to the base before the access, and the registers it loads. */
static int offset;
static int nb_loaded;
static int width;
static uint64_t hash;

static void map(int page, uint64_t flags)
{
    uint64_t addr = REGION + page * PAGE;

    table[page] = flags ? addr | flags : 0;
    asm volatile("dsb ishst\n\ttlbi vaae1is, %0\n\tdsb ish\n\tisb"
                 : : "r"(addr >> 12) : "memory");
}

static void map_region(void)
{
    uint64_t ttbr, *l1, *l2;

    for (int i = 0; i < 512; i++) {
        table[i] = (REGION + i * PAGE) | PTE_VALID;
    }
    asm volatile("mrs %0, ttbr0_el1" : "=r"(ttbr));
    l1 = (uint64_t *)ttbr;
    l2 = (uint64_t *)(l1[REGION >> 30 & 511] & 0xfffffffff000ull);
    l2[REGION >> 21 & 511] = 0;
    asm volatile("dsb ishst\n\ttlbi vmalle1is\n\tdsb ish\n\tisb");
    l2[REGION >> 21 & 511] = (uintptr_t)table | 3;
    asm volatile("dsb ishst\n\tisb");
}

static void error(const char *what)
{
    if (errors++ < 20) {
        ml_printf("%x at %lx: %s\n", insn, in.x[0], what);
    }
}

static bool same_window(const uint8_t *a, const uint8_t *b, int from, int to)
{
    for (int i = from; i < to; i++) {
        if (a[i] != b[i]) {
            return false;
        }
    }
    return true;
}

static bool on_fault(const struct rcg_state *s)
{
    const uint8_t *now = (uint8_t *)BOUNDARY - WINDOW;

    faults++;
    hash = rcg_mix(rcg_mix(hash, rcg_esr), rcg_far);
    for (int i = 0; i < 30; i++) {
        if (s->x[i] != in.x[i] && (is_store || (i != 2 && i != 3))) {
            error("a register changed before a fault");
        }
    }
    for (int i = 0; i < 32; i++) {
        if ((s->v[i][0] != in.v[i][0] || s->v[i][1] != in.v[i][1]) &&
            (is_store || i < 2 || i >= 2 + nb_loaded)) {
            error("a V register changed before a fault");
        }
    }
    if (s->sp != in.sp || s->nzcv != in.nzcv) {
        error("SP or the flags changed before a fault");
    }
    if (rcg_elr != (uintptr_t)rcg_code) {
        error("wrong ELR");
    }
    /* The page above is not mapped, so it cannot have changed. */
    if (!in_parts && !same_window(now, before, 0, WINDOW)) {
        error("a store was made before it faulted");
    }
    if ((rcg_esr >> 26 & 0x3f) != 0x25 || (rcg_esr & 0x3c) == 0x20) {
        /* Not a page that is missing, but alignment. */
        return false;
    }
    if (faults > 1) {
        error("it faulted twice");
        return false;
    }
    map(2, PTE_VALID);
    return true;
}

static void run_form(void)
{
    int nb_faults = 0;

    rcg_code[0] = insn;
    rcg_code[1] = rcg_branch_to(&rcg_code[1], rcg_leave);
    rcg_sync_code(0, 2);
    hash = RCG_HASH_INIT;
    for (int access = 0; access < 2; access++) {
        for (int at = -width - 1; at <= 1; at++) {
            uint8_t *window = (uint8_t *)BOUNDARY - WINDOW;

            /* How it is to end. */
            in.x[0] = BOUNDARY + at - offset;
            in.x[1] = 0;
            rcg_fill((uintptr_t)window, 2 * WINDOW, 0x3c);
            for (int i = 0; i < 2 * WINDOW; i++) {
                before[i] = window[i];
            }
            rcg_run_at(0, &in, &want);
            if (rcg_esr) {
                /* It wants an aligned address. */
                hash = rcg_mix(rcg_mix(hash, rcg_esr), rcg_far);
                continue;
            }
            for (int i = 0; i < 2 * WINDOW; i++) {
                expected[i] = window[i];
            }

            rcg_fill((uintptr_t)window, 2 * WINDOW, 0x3c);
            map(2, access ? PTE_VALID | PTE_READ_ONLY : 0);
            faults = 0;
            rcg_fault_hook = on_fault;
            rcg_run_at(0, &in, &out);
            rcg_fault_hook = NULL;
            map(2, PTE_VALID);
            nb_faults += faults;
            if (!faults && (is_store || !access) && at + width > 0) {
                error("it did not fault");
            }
            for (int i = 0; i < 30; i++) {
                if (out.x[i] != want.x[i]) {
                    error("wrong register");
                }
            }
            for (int i = 0; i < 32; i++) {
                if (out.v[i][0] != want.v[i][0] ||
                    out.v[i][1] != want.v[i][1]) {
                    error("wrong V register");
                }
            }
            if (out.nzcv != want.nzcv || out.sp != want.sp) {
                error("wrong SP or flags");
            }
            if (!same_window(window, expected, 0, 2 * WINDOW)) {
                error("wrong memory");
            }
        }
    }
    ml_printf("%x %d %lx\n", insn, nb_faults, hash);
}

/* A form with an offset of 0 in each of the addressing modes. */
static void single(uint32_t base, int bytes, bool store)
{
    static const uint8_t options[] = { 2, 3, 6, 7 };

    width = bytes;
    is_store = store;
    in_parts = false;
    nb_loaded = 1;
    insn = base | 1 << 24 | 2;
    run_form();
    /* Unscaled, post- and pre-indexed. */
    offset = 8;
    insn = base | 8 << 12 | 2;
    run_form();
    insn = base | 3 << 10 | 8 << 12 | 2;
    run_form();
    offset = 0;
    insn = base | 1 << 10 | 8 << 12 | 2;
    run_form();
    for (int i = 0; i < 8; i++) {
        insn = base | 1 << 21 | 1 << 16 | options[i / 2] << 13 | (i & 1) << 12 |
               2 << 10 | 2;
        run_form();
    }
}

static void pair(uint32_t base, int bytes, bool store, bool vector)
{
    width = 2 * bytes;
    is_store = store;
    in_parts = store && vector;
    nb_loaded = 2;
    for (int mode = 1; mode < 4; mode++) {
        offset = mode == 1 ? 0 : 2 * bytes;
        insn = base | mode << 23 | 2 << 15 | 3 << 10 | 2;
        run_form();
    }
    offset = 0;
}

/* One to four whole V registers, and one element to all of a register. */
static void structures(void)
{
    static const uint32_t opcode[] = { 7, 10, 6, 2 };

    in_parts = true;
    for (int load = 0; load < 2; load++) {
        is_store = !load;
        for (int q = 0; q < 2; q++) {
            for (int n = 0; n < 4; n++) {
                width = (8 << q) * (n + 1);
                nb_loaded = n + 1;
                insn = 0x0c000002 | q << 30 | load << 22 | opcode[n] << 12;
                run_form();
                /* Post-indexed by the size, and by X1. */
                insn |= 1 << 23;
                run_form();
                insn |= 31 << 16;
                run_form();
            }
        }
    }
    nb_loaded = 1;
    for (uint32_t size = 0; size < 4; size++) {
        width = 1 << size;
        insn = 0x4d40c002 | size << 10;
        run_form();
        insn |= 0x9f << 16;
        run_form();
    }
    in_parts = false;
}

/*
 * What needs an aligned address, so that only one that is wholly on the upper
 * page can fault: exclusives, and the atomics that a CPU may have.
 */
static void atomics(void)
{
    static const uint32_t insns[] = {
        0x085f7c02,             /* ldxr w2, [x0] */
        /* ldadd, ldclr, ldeor, ldset and swp w3, w2, [x0] */
        0x38230002, 0x38231002, 0x38232002, 0x38233002, 0x38238002,
        0x08a27c03,             /* cas w2, w3, [x0] */
    };

    for (uint32_t size = 0; size < 4; size++) {
        for (int i = 0; i < sizeof(insns) / sizeof(insns[0]); i++) {
            insn = insns[i] | size << 30;
            width = 1 << size;
            is_store = i;
            run_form();
        }
    }
}

int main(void)
{
    rcg_init();
    map_region();
    for (int i = 0; i < 30; i++) {
        in.x[i] = 0x1122334455667788ull * (i + 1);
    }
    for (int i = 0; i < 32; i++) {
        in.v[i][0] = 0x0123456789abcdefull * (i + 1);
        in.v[i][1] = 0xfedcba9876543210ull * (i + 1);
    }
    in.sp = BOUNDARY;
    in.nzcv = 0x60000000;

    for (uint32_t size = 0; size < 4; size++) {
        for (uint32_t opc = 0; opc < 4; opc++) {
            if (opc > 1 && (size == 3 || (size == 2 && opc == 3))) {
                /* PRFM and what does not exist. */
                continue;
            }
            single(0x38000000 | size << 30 | opc << 22, 1 << size, !opc);
        }
        for (uint32_t opc = 0; opc < 2; opc++) {
            single(0x3c000000 | size << 30 | opc << 22, 1 << size, !opc);
        }
        /* STLR and LDAR. */
        for (uint32_t l = 0; l < 2; l++) {
            insn = 0x089ffc02 | size << 30 | l << 22;
            width = 1 << size;
            is_store = !l;
            in_parts = false;
            run_form();
            /* STLUR and LDAPUR, with an offset. */
            offset = 24;
            insn = 0x19000002 | size << 30 | l << 22 | 24 << 12;
            run_form();
            offset = 0;
        }
    }
    single(0x3c800000, 16, true);
    single(0x3cc00000, 16, false);
    pair(0x28000000, 4, true, false);
    pair(0x28400000, 4, false, false);
    pair(0x68400000, 4, false, false);
    pair(0xa8000000, 8, true, false);
    pair(0xa8400000, 8, false, false);
    for (uint32_t size = 0; size < 3; size++) {
        pair(0x2c000000 | size << 30, 4 << size, true, true);
        pair(0x2c400000 | size << 30, 4 << size, false, true);
    }
    structures();
    atomics();
    ml_printf("%d errors\n", errors);
    return errors != 0;
}
