/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * What the tests of PowerPC's RCG gadgets need of the machine: see
 * docs/devel/tcg-rcg.rst. 32-bit CPUs run on 40p, whose ISA bus has simple
 * devices to print and exit with, and 64-bit ones on pseries.
 */

#ifndef RCG_TEST_H
#define RCG_TEST_H

#include "../../multiarch/system/rcg-common.h"
#include "rcg-low.h"
#include "minilib.h"

typedef unsigned long ulong;

struct rcg_state {
    ulong gpr[32];
    ulong cr, xer, ctr, lr, pc, msr, vector, dar, dsisr, unused;
    uint64_t fpscr;
    uint64_t fpr[RCG_NB_FPR];
    uint64_t vscr[2] __attribute__((aligned(16)));
    uint64_t vr[RCG_NB_FPR][2];
};

_Static_assert(offsetof(struct rcg_state, fpscr) == RCG_FPSCR &&
               offsetof(struct rcg_state, vscr) == RCG_VSCR &&
               sizeof(struct rcg_state) == RCG_STATE_SIZE, "rcg-low.h");

#define rcg_in      (*(struct rcg_state *)RCG_IN)
#define rcg_out     (*(struct rcg_state *)RCG_OUT)
#define rcg_flags   (*(uint32_t *)RCG_FLAGS)

void rcg_run(void);

#define MSR_SF      (1ull << 63)
#define MSR_VEC     0x02000000
#define MSR_PR      0x4000
#define MSR_FP      0x2000
#define MSR_ME      0x1000
#define MSR_FE0     0x0800
#define MSR_FE1     0x0100
#define MSR_DR      0x0010
#define MSR_LE      0x0001

/* The exception that ends a case is that of a trap. */
#define VECTOR_TRAP 0x700
#define INSN_TRAP   0x7fe00008

/* What a case may use is mapped here, from RCG_MEM on: see rcg_map(). */
#define RCG_EA      0x10000000ul
#define PAGE        0x1000

extern uint8_t rcg_mem[2 * PAGE];

enum { MAP_NONE, MAP_READ, MAP_WRITE };

static inline ulong mfmsr(void)
{
    ulong v;

    asm volatile("mfmsr %0" : "=r"(v));
    return v;
}

static inline uint32_t mfpvr(void)
{
    ulong v;

    asm volatile("mfspr %0, 287" : "=r"(v));
    return v;
}

#ifdef __powerpc64__

extern long out4;
long hcall(ulong fn, ulong a, ulong b, ulong c, ulong d);

#define H_REMOVE        0x04
#define H_ENTER         0x08
#define H_PUT_TERM_CHAR 0x58
#define H_RTAS          0xf000
#define RTAS_POWER_OFF  0x2003
#define RTAS_OS_TERM    0x201f
/* What spapr_hpt_shift_for_ramsize() makes of 256 MiB. */
#define HPT_SHIFT       21

static inline void rcg_putc(char c)
{
    while (hcall(H_PUT_TERM_CHAR, 0, 1, (ulong)c << 56, 0) == 1) {
        /* H_BUSY */
    }
}

/* With -action panic=exit-failure, QEMU's exit status is ok's inverse. */
static inline void __attribute__((noreturn)) rcg_exit(bool ok)
{
    static uint32_t args[8] __attribute__((aligned(8)));

    args[0] = ok ? RTAS_POWER_OFF : RTAS_OS_TERM;
    args[1] = ok ? 2 : 1;
    args[2] = 1;
    hcall(H_RTAS, (ulong)args, 0, 0, 0);
    for (;;) {
    }
}

static inline void rcg_mmu_init(void)
{
    /* A segment of 256 MiB with 4 KiB pages, whose VSID is its number. */
    ulong esid = (RCG_EA & ~0xffffffful) | 1ul << 27 | 1, vsid = 1ul << 12;

    asm volatile("slbmte %0, %1; isync" : : "r"(vsid), "r"(esid));
}

/* Maps page i from RCG_EA to that of rcg_mem, in the way that how says. */
static inline void rcg_map(int i, int how)
{
    static long pte[2] = { -1, -1 };
    ulong ea = RCG_EA + i * PAGE, page = (ea & 0xfffffff) >> 12;
    ulong va = 1ul << 28 | (ea & 0xfffffff);

    if (pte[i] >= 0) {
        hcall(H_REMOVE, 0, pte[i], 0, 0);
        pte[i] = -1;
    }
    if (how != MAP_NONE) {
        ulong group = (1 ^ page) & ((1ul << (HPT_SHIFT - 7)) - 1);

        if (hcall(H_ENTER, 0, group * 8, (va >> 23) << 7 | 1,
                  (ulong)&rcg_mem[i * PAGE] | 0x190 |
                  (how == MAP_READ ? 3 : 2))) {
            ml_printf("H_ENTER failed\n");
            rcg_exit(false);
        }
        pte[i] = out4;
    }
}

#else

#ifdef RCG_POWERMAC_G5

/* A 32-bit program for a 64-bit CPU: its AGP bus has the same two devices. */
#define RCG_IO          0xf0000000
#define RCG_PCI_ADDR    0xf0800000
#define RCG_PCI_DATA    0xf0c00000
#define RCG_MMIO        0x91000000
#define RCG_SERIAL      0x1000

#else

#define RCG_IO          0x80000000
#define RCG_PCI_ADDR    0x80000cf8
#define RCG_PCI_DATA    0x80000cfc
#define RCG_MMIO        0xc1000000
#define RCG_SERIAL      0x3f8

#endif

/* The ISA bus's ports: a serial port at 0x3f8, and the machine's own. */
static inline void rcg_outb(ulong port, uint8_t v)
{
    asm volatile("stbx %0, 0, %1; eieio" : : "r"(v), "r"(RCG_IO + port));
}

static inline void rcg_pci_config(int slot, int reg, uint32_t v)
{
    /* On bus 0 */
    asm volatile("stwbrx %0, 0, %1; eieio; stwbrx %2, 0, %3; eieio"
                 : : "r"(1u << 31 | slot << 11 | reg), "r"(RCG_PCI_ADDR),
                     "r"(v), "r"(RCG_PCI_DATA));
}

static inline void rcg_putc(char c)
{
#ifdef RCG_POWERMAC_G5
    rcg_pci_config(5, 0x10, RCG_SERIAL);        /* BAR 0 */
    rcg_pci_config(5, 4, 1);                    /* I/O accesses on */
#endif
    rcg_outb(RCG_SERIAL, c);
}

/* A pvpanic device ends QEMU: with -action panic=exit-failure if it panics. */
static inline void __attribute__((noreturn)) rcg_exit(bool ok)
{
#ifdef RCG_POWERMAC_G5
    rcg_pci_config(4, 0x10, RCG_MMIO);          /* BAR 0 */
#else
    rcg_pci_config(4, 0x10, RCG_MMIO - 0xc0000000);
#endif
    rcg_pci_config(4, 4, 2);                    /* memory accesses on */
    *(volatile uint8_t *)RCG_MMIO = ok ? 4 : 1;
    asm volatile("eieio");
    for (;;) {
    }
}

static uint32_t rcg_htab[0x10000 / 4] __attribute__((aligned(0x10000)));

static inline void rcg_mmu_init(void)
{
    asm volatile("mtspr 25, %0; mtsr 1, %1; isync"
                 : : "r"(rcg_htab), "r"(1));
}

static inline void rcg_map(int i, int how)
{
    ulong ea = RCG_EA + i * PAGE, page = (ea & 0xfffffff) >> 12;
    volatile uint32_t *pte = &rcg_htab[((1 ^ page) & 0x3ff) * 16];

    pte[0] = 0;
    asm volatile("sync; tlbie %0; sync; isync" : : "r"(ea));
    if (how != MAP_NONE) {
        pte[1] = (ulong)&rcg_mem[i * PAGE] | 0x190 | (how == MAP_READ ? 3 : 2);
        pte[0] = 1u << 31 | 1 << 7 | page >> 10;
    }
    asm volatile("sync; isync");
}

#endif

/* A cheaper hash than rcg_hash(), for the many registers there are. */
struct rcg_sum {
    uint32_t a, b;
};

static inline void rcg_add(struct rcg_sum *s, const void *p, size_t n)
{
    const uint32_t *w = p;

    for (n /= 4; n; n--) {
        s->a = (s->a ^ *w++) * 0x01000193;
        s->b = (s->b << 7 | s->b >> 25) + s->a;
    }
}

static inline uint64_t rcg_sum(const struct rcg_sum *s)
{
    return (uint64_t)s->a << 32 | s->b;
}

#endif /* RCG_TEST_H */
