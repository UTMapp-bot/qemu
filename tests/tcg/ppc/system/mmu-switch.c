/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Address translation on a 32-bit PowerPC with a hashed page table, while the
 * segment registers, BATs and page table entries change in a random order. QEMU
 * keeps the TLB entries of the last few sets of segment registers, and must not
 * use one after it was invalidated.
 *
 * Two segments of 256 MiB have a few pages each, whose frames hold a number and
 * code that returns it. A model says which frame each access should find.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "rcg-test.h"

#define NB_SEG      2
#define NB_PAGES    64
#define NB_VSID     5
#define NB_FRAMES   12
#define NB_BLOCKS   2
/* What BATs of the two sizes map; the first one is half of the pages. */
#define SMALL_BAT   0x20000
#define LARGE_BAT   0x400000
#define STEPS       400000

#define EA(seg, page)   (((seg) + 1u) << 28 | (page) * PAGE)
/* So that each page of each has a group of the page table of its own. */
#define VSID(v)         (((v) + 1u) * NB_PAGES)

/* 0: number, 4 and 8: code to return it, 12: for stores */
static uint32_t frames[NB_FRAMES][PAGE / 4] __attribute__((aligned(PAGE)));
/* Memory after the program, which the machine wants to be less than 1 MiB */
#define blocks ((uint32_t (*)[LARGE_BAT / PAGE][PAGE / 4])LARGE_BAT)

/* The model */
static int sr[NB_SEG], pte_frame[NB_VSID][NB_PAGES];
/* For data and code: the segment, or -1, the block, and its size */
static struct {
    int seg, block;
    bool large;
} bat[2];

void __sys_outc(char c)
{
    rcg_putc(c);
}

static uint32_t next(uint32_t n)
{
    static uint32_t s = 1;

    s = s * 1664525 + 1013904223;
    return (s >> 8) % n;
}

static void fill(uint32_t *page, uint32_t n)
{
    page[0] = n;
    page[1] = 0x38600000 | n;           /* li 3, n */
    page[2] = 0x4e800020;               /* blr */
    asm volatile("dcbst 0, %0; sync; icbi 0, %0; sync; isync" : : "r"(page));
}

static uint32_t *expected(int seg, int page, bool code)
{
    if (bat[code].seg == seg && (bat[code].large || page < NB_PAGES / 2)) {
        return blocks[bat[code].block][page];
    }
    return frames[pte_frame[sr[seg]][page]];
}

static void set_sr(int seg, int v)
{
    sr[seg] = v;
    asm volatile("mtsrin %0, %1; isync" : : "r"(VSID(v)), "r"(EA(seg, 0)));
}

/* The same with a load from there before it has to have an effect */
static void set_sr_and_load(int seg, int v, int page)
{
    uint32_t msr = mfmsr(), t;

    sr[seg] = v;
    asm volatile("mtmsr %3; isync; mtsrin %1, %2; lwz %0, 0(%2);"
                 "mtmsr %4; isync"
                 : "=&r"(t) : "r"(VSID(v)), "b"(EA(seg, page)),
                   "r"(msr | 0x10), "r"(msr));
}

static void set_pte(int v, int page, int frame)
{
    volatile uint32_t *pte = &rcg_htab[(VSID(v) ^ page) * 16];

    pte_frame[v][page] = frame;
    pte[0] = 0;
    asm volatile("sync");
    pte[1] = (ulong)frames[frame] | 0x190 | 2;
    asm volatile("eieio");
    pte[0] = 1u << 31 | VSID(v) << 7;
}

/* A page of a segment, which need not be the one it was used through */
static void tlbie(int page)
{
    asm volatile("sync; tlbie %0" : : "r"(EA(next(NB_SEG), page)));
}

static void set_bat(bool code, int seg, int block, bool large)
{
    uint32_t upper = 0, lower = 0;

    bat[code].seg = seg;
    bat[code].block = block;
    bat[code].large = large;
    if (seg >= 0) {
        uint32_t length = (large ? LARGE_BAT : SMALL_BAT) / 0x20000 - 1;

        upper = EA(seg, 0) | length << 2 | 3;
        lower = (ulong)blocks[block] | 0x10 | 2;
    }
    if (code) {
        asm volatile("mtspr 531, %0; mtspr 530, %1; isync"
                     : : "r"(lower), "r"(upper));
    } else {
        asm volatile("mtspr 539, %0; mtspr 538, %1; isync"
                     : : "r"(lower), "r"(upper));
    }
}

static uint32_t load(uint32_t ea)
{
    uint32_t v, msr = mfmsr();

    asm volatile("mtmsr %2; isync; lwz %0, 0(%1); mtmsr %3; isync"
                 : "=&r"(v) : "b"(ea), "r"(msr | 0x10), "r"(msr));
    return v;
}

static void store(uint32_t ea, uint32_t v)
{
    uint32_t msr = mfmsr();

    asm volatile("mtmsr %2; isync; stw %0, 0(%1); mtmsr %3; isync"
                 : : "r"(v), "b"(ea), "r"(msr | 0x10), "r"(msr) : "memory");
}

static uint32_t call(uint32_t ea)
{
    register uint32_t v asm("r3");
    uint32_t msr = mfmsr();

    asm volatile("mtmsr %2; isync; mtctr %1; bctrl; mtmsr %3; isync"
                 : "=&r"(v) : "r"(ea), "r"(msr | 0x20), "r"(msr)
                 : "ctr", "lr");
    return v;
}

/* Some are used more than others. */
static int next_page(void)
{
    return next(2) ? next(NB_PAGES) : next(4) * (NB_PAGES / 4);
}

static bool check(int step)
{
    int seg = next(NB_SEG), page = next_page(), kind = next(4);
    uint32_t *want = expected(seg, page, kind == 0), got, ea = EA(seg, page);

    if (kind == 0) {
        got = call(ea + 4);
    } else if (kind == 1) {
        store(ea + 12, step);
        got = want[3] == step ? want[0] : 0;
    } else {
        got = load(ea);
    }
    if (got != want[0]) {
        ml_printf("step %d, segment %d, page %d, %s: %x, not %x\n", step, seg,
                  page, kind == 0 ? "code" : kind == 1 ? "store" : "load",
                  got, want[0]);
        return false;
    }
    return true;
}

int test_main(void)
{
    int checks = 0;

    for (int i = 0; i < NB_FRAMES; i++) {
        fill(frames[i], 0x100 + i);
    }
    for (int i = 0; i < NB_BLOCKS; i++) {
        for (int j = 0; j < NB_PAGES; j++) {
            fill(blocks[i][j], 0x1000 * (i + 1) + j);
        }
    }
    /* This code runs with instruction addresses translated by a BAT. */
    asm volatile("mtspr 25, %0; mtspr 529, %1; mtspr 528, %2; isync"
                 : : "r"(rcg_htab), "r"(0x12), "r"(0x7ff << 2 | 3));
    set_bat(false, -1, 0, false);
    set_bat(true, -1, 0, false);
    for (int v = 0; v < NB_VSID; v++) {
        for (int page = 0; page < NB_PAGES; page++) {
            set_pte(v, page, next(NB_FRAMES));
        }
    }
    for (int seg = 0; seg < NB_SEG; seg++) {
        set_sr(seg, seg);
    }

    for (int step = 0; step < STEPS; step++) {
        switch (next(64)) {
        case 0:
            set_sr_and_load(next(NB_SEG), next(NB_VSID), next_page());
            break;
        case 1 ... 13:
            /* A process has more than one segment, and some are shared. */
            set_sr(0, next(NB_VSID));
            if (!next(8)) {
                set_sr(1, next(NB_VSID));
            }
            break;
        case 14 ... 17:
            {
                int page = next_page();

                set_pte(next(NB_VSID), page, next(NB_FRAMES));
                tlbie(page);
                asm volatile("sync; isync");
            }
            break;
        case 18 ... 27:
            /* Sometimes more than can be flushed page by page */
            for (int i = next(next(8) ? 15 : 40); i >= 0; i--) {
                int page = next_page();

                set_pte(next(NB_VSID), page, next(NB_FRAMES));
                tlbie(page);
            }
            asm volatile("sync; isync");
            break;
        case 28:
            /* A CPU's TLB has 64 sets, and each tlbie empties one. */
            for (int i = 0; i < 10; i++) {
                set_pte(next(NB_VSID), next_page(), next(NB_FRAMES));
            }
            for (int set = 0; set < 64; set++) {
                asm volatile("sync; tlbie %0; sync"
                             : : "r"(0x100000 + set * PAGE));
            }
            asm volatile("isync");
            break;
        case 29 ... 32:
            set_bat(next(2), (int)next(NB_SEG + 1) - 1, next(NB_BLOCKS),
                    next(2));
            break;
        default:
            if (!check(step)) {
                rcg_exit(false);
            }
            checks++;
        }
    }
    ml_printf("%d checks passed\n", checks);
    rcg_exit(true);
}
