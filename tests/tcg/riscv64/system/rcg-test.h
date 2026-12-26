/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * What the tests of RCG's gadgets for RV64 share: running an instruction with
 * every register loaded before and stored after, and catching the exceptions
 * that it raises.
 *
 * RCG is to do what TCG does without it. The tests print hashes of the
 * results, which tests/tcg/scripts/rcg-diff.sh compares with those of a run
 * with -accel tcg,rcg=off. They also compare those with a build that has a
 * JIT: see docs/devel/tcg-rcg.rst.
 *
 * The tests run in M-mode, with mstatus.MPRV set so that their loads and
 * stores are translated: RAM and the UART are mapped where they are, and
 * rcg_map() maps a page at RCG_PAGES.
 */

#ifndef RCG_TEST_H
#define RCG_TEST_H

#include <minilib.h>
#include "../../multiarch/system/rcg-common.h"

#define PAGE 4096

/*
 * All registers that instructions compute with. ra takes the test to the
 * instructions, so its value is their address, and x[1] does not count.
 */
struct rcg_state {
    uint64_t x[32];
    uint64_t f[32];
    uint64_t fcsr;
};
_Static_assert(offsetof(struct rcg_state, fcsr) == 512, "rcg_run() needs this");

/* The first exception of the last run, or 0 in rcg_count. */
uint64_t rcg_cause, rcg_tval, rcg_epc, rcg_count;
/*
 * If set, what an exception calls with the registers at it. It returns whether
 * to run the instruction again, or else end the run.
 */
bool (*rcg_fault_hook)(const struct rcg_state *at_fault);
struct rcg_state rcg_fault_state;

/* The registers but ra and a0, as rcg_run() loads and stores them at a0. */
asm(".macro rcg_gprs op\n"
    "    .irp n, 2,3,4,5,6,7,8,9,11,12,13,14,15,16,17,18,19,20,21,22,23,"
    "24,25,26,27,28,29,30,31\n"
    "    \\op x\\n, \\n * 8(a0)\n"
    "    .endr\n"
    ".endm\n"
    ".macro rcg_fprs op\n"
    "    .irp n, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,"
    "23,24,25,26,27,28,29,30,31\n"
    "    \\op f\\n, 256 + \\n * 8(a0)\n"
    "    .endr\n"
    ".endm\n"
    ".macro rcg_callee op\n"
    "    .irp n, 1,3,4,8,9,18,19,20,21,22,23,24,25,26,27\n"
    "    \\op x\\n, \\n * 8(sp)\n"
    "    .endr\n"
    "    .irp n, 8,9,18,19,20,21,22,23,24,25,26,27\n"
    "    f\\op f\\n, 256 + \\n * 8(sp)\n"
    "    .endr\n"
    ".endm\n"

    "    .text\n"
    "    .global rcg_run, rcg_leave, rcg_exception\n"
    "    .balign 4\n"
    /* void rcg_run(const struct rcg_state *in, *out, const void *code) */
    "rcg_run:\n"
    "    addi sp, sp, -528\n"
    "    rcg_callee sd\n"
    "    sd a1, 0(sp)\n"
    "    la t0, rcg_sp\n"
    "    sd sp, 0(t0)\n"
    "    mv ra, a2\n"
    "    ld t0, 512(a0)\n"
    "    csrw fcsr, t0\n"
    "    rcg_fprs fld\n"
    "    rcg_gprs ld\n"
    "    ld a0, 80(a0)\n"
    "    jr ra\n"

    /* Where the code goes at its end. */
    "    .balign 4\n"
    "rcg_leave:\n"
    "    csrw mscratch, a0\n"
    "    ld a0, rcg_sp\n"
    "    ld a0, 0(a0)\n"
    "    rcg_gprs sd\n"
    "    rcg_fprs fsd\n"
    "    csrr t0, mscratch\n"
    "    sd t0, 80(a0)\n"
    "    csrr t0, fcsr\n"
    "    sd t0, 512(a0)\n"
    "    ld sp, rcg_sp\n"
    "    rcg_callee ld\n"
    "    addi sp, sp, 528\n"
    "    ret\n"

    /*
     * An exception of the code. Without a hook, notes it and goes to
     * rcg_leave, with the registers as they are. With one, calls it with the
     * state, and runs the instruction again if it says so.
     */
    "    .balign 4\n"
    "rcg_exception:\n"
    "    csrw mscratch, a0\n"
    "    la a0, rcg_fault_state\n"
    "    rcg_gprs sd\n"
    "    sd ra, 8(a0)\n"
    "    rcg_fprs fsd\n"
    "    csrr t0, mscratch\n"
    "    sd t0, 80(a0)\n"
    "    csrr t0, fcsr\n"
    "    sd t0, 512(a0)\n"
    "    ld t0, rcg_count\n"
    "    addi t1, t0, 1\n"
    "    la t2, rcg_count\n"
    "    sd t1, 0(t2)\n"
    "    bnez t0, 1f\n"
    "    csrr t0, mcause\n"
    "    la t1, rcg_cause\n"
    "    sd t0, 0(t1)\n"
    "    csrr t0, mtval\n"
    "    la t1, rcg_tval\n"
    "    sd t0, 0(t1)\n"
    "    csrr t0, mepc\n"
    "    la t1, rcg_epc\n"
    "    sd t0, 0(t1)\n"
    "1:\n"
    "    ld t0, rcg_fault_hook\n"
    "    beqz t0, 2f\n"
    "    ld sp, rcg_sp\n"
    "    ld gp, 24(sp)\n"
    "    ld tp, 32(sp)\n"
    "    jalr t0\n"
    "    bnez a0, 3f\n"
    "2:\n"
    /* Without MPELP, as rcg_leave is no landing pad */
    "    li t0, 1 << 41\n"
    "    csrc mstatus, t0\n"
    "    la t0, rcg_leave\n"
    "    csrw mepc, t0\n"
    "3:\n"
    "    la a0, rcg_fault_state\n"
    "    ld t0, 512(a0)\n"
    "    csrw fcsr, t0\n"
    "    rcg_fprs fld\n"
    "    ld ra, 8(a0)\n"
    "    rcg_gprs ld\n"
    "    ld a0, 80(a0)\n"
    "    mret\n");

void rcg_run(const struct rcg_state *in, struct rcg_state *out,
             const void *code);
uint64_t rcg_sp;
/* rcg-boot.S starts with this. */
uint8_t rcg_stack[65536] __attribute__((aligned(16)));

void __sys_outc(char c)
{
    *(volatile uint8_t *)0x10000000 = c;
}

/* Sv39: gigapages, and one table each for the 2 MiB and 4 KiB below them. */
#define RCG_PAGES (0x4000000000ull - 0x40000000ull)
#define PTE_V 1
#define PTE_R 2
#define PTE_W 4
#define PTE_RWUAD 0xd7
static uint64_t rcg_pt[3][512] __attribute__((aligned(PAGE)));
/* What rcg_map() maps: the memory that instructions access */
static uint8_t rcg_mem[2 * PAGE] __attribute__((aligned(PAGE)));

/* Maps page n of rcg_mem at RCG_PAGES with the given permissions, or not. */
static void rcg_map(int n, unsigned pte)
{
    rcg_pt[2][n] = (uintptr_t)&rcg_mem[n * PAGE] >> 12 << 10 | pte;
    asm volatile("sfence.vma" : : : "memory");
}

void rcg_init(void)
{
    /* PMP: everything, for the less privileged modes too */
    asm volatile("csrw pmpaddr0, %0; csrw pmpcfg0, %1"
                 : : "r"(-1ul >> 10), "r"(0x1fl));
    /* The UART and RAM */
    rcg_pt[0][0] = 0 << 10 | PTE_RWUAD;
    rcg_pt[0][2] = 0x80000ull << 10 | PTE_RWUAD;
    rcg_pt[0][255] = (uintptr_t)rcg_pt[1] >> 12 << 10 | PTE_V;
    rcg_pt[1][0] = (uintptr_t)rcg_pt[2] >> 12 << 10 | PTE_V;
    rcg_map(0, PTE_RWUAD);
    rcg_map(1, PTE_RWUAD);
    asm volatile("csrw satp, %0; sfence.vma"
                 : : "r"(8ull << 60 | (uintptr_t)rcg_pt >> 12));
    /* MPRV with MPP = U, which is also what a trap's MRET leaves; FS = 3 */
    asm volatile("csrc mstatus, %0; csrs mstatus, %1"
                 : : "r"(3l << 11), "r"(1l << 17 | 3l << 13));
}

/* A hash of what a run left: 64-bit words, for speed. */
static inline uint64_t rcg_mix(uint64_t h, uint64_t v)
{
    h = (h ^ v) * 0x9e3779b97f4a7c15ull;
    return h ^ h >> 32;
}

static uint64_t rcg_hash_state(uint64_t h, const struct rcg_state *s)
{
    for (int i = 2; i < 32; i++) {
        h = rcg_mix(h, s->x[i]);
    }
    for (int i = 0; i < 32; i++) {
        h = rcg_mix(h, s->f[i]);
    }
    h = rcg_mix(h, s->fcsr);
    if (rcg_count) {
        h = rcg_mix(rcg_mix(rcg_mix(h, rcg_cause), rcg_tval), rcg_epc);
    }
    return rcg_mix(h, rcg_count);
}

/*
 * Runs a case: its registers go in and out, and h, the hash, goes on with the
 * result.
 */
static inline uint64_t rcg_step(uint64_t h, const struct rcg_state *in,
                         const void *code)
{
    static struct rcg_state out;

    rcg_count = 0;
    rcg_run(in, &out, code);
    return rcg_hash_state(h, &out);
}

/* What the registers that a case does not name hold */
static void rcg_state_init(struct rcg_state *s)
{
    for (int i = 0; i < 32; i++) {
        s->x[i] = 0x1111111111111111ull * (i & 15) + i;
        s->f[i] = 0x4000000000000000ull + ((uint64_t)i << 40);
    }
    s->fcsr = 0;
}

#endif /* RCG_TEST_H */
