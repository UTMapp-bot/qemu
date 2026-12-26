/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Address translation on a PowerPC 970 while its SLB and the page table change
 * in a random order. QEMU keeps the TLB entries of the last few contents of the
 * SLB, and must not use one after it was invalidated. mmu-switch.c does the same
 * for 32-bit CPUs.
 *
 * A few segments have some pages each, whose frames hold a number and code that
 * returns it. A model says which frame each access should find. This is 32-bit
 * code, like the kernel of Mac OS X.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "rcg-test.h"

#define NB_SEG      4
#define NB_PAGES    64
#define NB_VSID     6
#define NB_FRAMES   12
#define NB_PROCS    12
#define STEPS       600000

#define EA(seg, page)   (((seg) + 1u) << 28 | (page) * PAGE)
/* So that each page of each has a group of the page table of its own */
#define VSID(v)         (((v) + 1u) * NB_PAGES)
#define HTAB_SIZE       0x40000

/* 0: number, 4 and 8: code to return it, 12: for stores */
static uint32_t frames[NB_FRAMES][PAGE / 4] __attribute__((aligned(PAGE)));
static uint32_t htab[HTAB_SIZE / 4] __attribute__((aligned(HTAB_SIZE)));

/* The model. A segment that is not mapped has -1. */
static int seg_vsid[NB_SEG], seg_slot[NB_SEG], pte_frame[NB_VSID][NB_PAGES];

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

/* The assembler has these for 64-bit code only */
static void slbmte(uint32_t rs, uint32_t rb)
{
    register uint32_t r4 asm("r4") = rs, r5 asm("r5") = rb;

    asm volatile(".long 0x7c802b24" : : "r"(r4), "r"(r5));
}

static void slbie(uint32_t rb)
{
    register uint32_t r5 asm("r5") = rb;

    asm volatile(".long 0x7c002b64" : : "r"(r5));
}

static void slbia(void)
{
    asm volatile(".long 0x7c0003e4");
    for (int seg = 0; seg < NB_SEG; seg++) {
        seg_vsid[seg] = -1;
    }
}

static void isync(void)
{
    asm volatile("isync");
}

/* With slbmte, or with mtsrin, which has a fixed entry for each segment */
static void map_segment(int seg, int v, bool mtsrin)
{
    int slot = mtsrin ? seg + 1 : 16 + seg * 8 + next(8);

    if (seg_vsid[seg] >= 0 && seg_slot[seg] != slot) {
        slbie(EA(seg, 0));
        /* Two entries for a segment are an error, so be done with the first */
        isync();
    } else if (seg_vsid[seg] >= 0 && seg_vsid[seg] != v && !mtsrin) {
        slbie(EA(seg, 0));
    }
    seg_vsid[seg] = v;
    seg_slot[seg] = slot;
    if (mtsrin) {
        asm volatile("mtsrin %0, %1" : : "r"(VSID(v)), "r"(EA(seg, 0)));
    } else {
        slbmte(VSID(v) << 12, EA(seg, 0) | 1 << 27 | slot);
    }
}

static void set_pte(int v, int page, int frame)
{
    volatile uint32_t *pte = &htab[(VSID(v) ^ page) * 32];

    pte_frame[v][page] = frame;
    pte[1] = 0;
    asm volatile("sync");
    pte[2] = 0;
    pte[3] = (ulong)frames[frame] | 0x190 | 2;
    asm volatile("eieio");
    pte[0] = 0;
    /* The virtual address from bit 23 on, and that it is valid */
    pte[1] = VSID(v) << 12 | 1;
}

/* RB has the page and as much of the VSID as fits */
static void tlbie(int v, int page)
{
    ulong rb = VSID(v) << 28 | page * PAGE;

    asm volatile("sync");
    if (next(4)) {
        asm volatile("tlbie %0" : : "r"(rb));
    } else {
        register ulong r5 asm("r5") = rb;

        asm volatile(".long 0x7c002a24" : : "r"(r5));   /* tlbiel */
    }
}

static uint32_t load(uint32_t ea)
{
    uint32_t v, msr = mfmsr();

    asm volatile("mtmsr %2; isync; lwz %0, 0(%1); mtmsr %3; isync"
                 : "=&r"(v) : "b"(ea), "r"(msr | 0x10), "r"(msr));
    return v;
}

/* Loads without anything that synchronizes the context before it */
static void load_early(uint32_t ea, uint32_t rs, uint32_t rb)
{
    register uint32_t r4 asm("r4") = rs, r5 asm("r5") = rb;
    uint32_t msr = mfmsr(), t;

    asm volatile("mtmsr %4; isync; .long 0x7c802b24; lwz %0, 0(%3);"
                 "mtmsr %5; isync"
                 : "=&r"(t) : "r"(r4), "r"(r5), "b"(ea), "r"(msr | 0x10),
                   "r"(msr));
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

/* Some are used more than others */
static int next_page(void)
{
    return next(2) ? next(NB_PAGES) : next(4) * (NB_PAGES / 4);
}

static bool check(int step)
{
    int seg = next(NB_SEG), page = next_page(), kind = next(4);
    uint32_t *want, got, ea = EA(seg, page);

    if (seg_vsid[seg] < 0) {
        map_segment(seg, next(NB_VSID), false);
        isync();
    }
    want = frames[pte_frame[seg_vsid[seg]][page]];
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

/* An address space: a few of these come back again and again */
static void switch_process(int p, bool mtsrin)
{
    if (!mtsrin) {
        slbia();
    }
    for (int seg = 0; seg < NB_SEG; seg++) {
        if (mtsrin || (p >> seg & 1) || seg == 0) {
            map_segment(seg, (p * (seg + 1) + seg) % NB_VSID, mtsrin);
        }
    }
    isync();
}

int test_main(void)
{
    int checks = 0;

    for (int i = 0; i < NB_FRAMES; i++) {
        fill(frames[i], 0x100 + i);
    }
    asm volatile("mtspr 25, %0; isync" : : "r"(htab));
    /* The segment of the program, for calls: the addresses are the physical ones */
    for (uint32_t page = 0; page < 256; page++) {
        /* Its VSID is 0, which is not one of the others */
        volatile uint32_t *pte = &htab[page * 32 + 4];

        pte[2] = 0;
        pte[3] = page * PAGE | 0x190 | 2;
        pte[0] = 0;
        pte[1] = 1;
    }
    slbmte(0, 1 << 27);
    slbia();
    for (int v = 0; v < NB_VSID; v++) {
        for (int page = 0; page < NB_PAGES; page++) {
            set_pte(v, page, next(NB_FRAMES));
        }
    }
    isync();

    for (int step = 0; step < STEPS; step++) {
        int seg = next(NB_SEG), page = next_page();

        switch (next(64)) {
        case 0:
            if (seg_vsid[seg] >= 0) {
                int v = next(NB_VSID), slot = seg_slot[seg];

                seg_vsid[seg] = v;
                load_early(EA(seg, page), VSID(v) << 12,
                           EA(seg, 0) | 1 << 27 | slot);
            }
            break;
        case 1 ... 8:
            switch_process(next(NB_PROCS), false);
            break;
        case 9 ... 10:
            switch_process(next(NB_PROCS), true);
            break;
        case 11 ... 13:
            map_segment(seg, next(NB_VSID), next(2));
            isync();
            break;
        case 14 ... 17:
            {
                int v = next(NB_VSID);

                set_pte(v, page, next(NB_FRAMES));
                tlbie(v, page);
                asm volatile("eieio; tlbsync; sync");
            }
            break;
        case 18 ... 26:
            /* Sometimes more than can be flushed page by page */
            for (int i = next(next(8) ? 15 : 40); i >= 0; i--) {
                int v = next(NB_VSID);

                page = next_page();
                set_pte(v, page, next(NB_FRAMES));
                tlbie(v, page);
            }
            asm volatile("eieio; tlbsync; sync; isync");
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
