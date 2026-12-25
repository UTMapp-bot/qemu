/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * What the tests of RCG's gadgets for AArch64 share: running instructions
 * that the test puts together, with every register loaded before and stored
 * after, and going on after the exceptions that they raise.
 *
 * RCG is to do what TCG does without it. The tests print hashes of the
 * results, which tests/tcg/scripts/rcg-diff.sh compares with those of a run
 * with -accel tcg,rcg=off. They also compare those with a build that has a
 * JIT: see docs/devel/tcg-rcg.rst.
 */

#ifndef RCG_TEST_H
#define RCG_TEST_H

#include <minilib.h>
#include "../../multiarch/system/rcg-common.h"

#define PAGE 4096

/*
 * All registers that instructions compute with. X30 takes the test to the
 * instructions, so its value is their address, and it does not count.
 */
struct rcg_state {
    uint64_t x[31];
    uint64_t sp;
    uint64_t nzcv;
    uint64_t fpsr;
    uint64_t fpcr;
    uint64_t unused;
    uint64_t v[32][2];
} __attribute__((aligned(16)));
_Static_assert(offsetof(struct rcg_state, v) == 288, "rcg_run() needs this");

/* What the last run's exception left, or 0 in rcg_esr if it raised none. */
uint64_t rcg_esr, rcg_elr, rcg_far, rcg_spsr;
/*
 * If set, what an exception calls with the registers at it. It returns whether
 * to run the instruction again, or else end the run.
 */
bool (*rcg_fault_hook)(const struct rcg_state *at_fault);
struct rcg_state rcg_fault_state;
static uint64_t rcg_fault_stack[512] __attribute__((aligned(16), used));

/* The registers as rcg_run() loads and stores them, from and to X0. */
asm(".macro rcg_gprs op\n"
    "    \\op x2, x3, [x0, #16]\n"
    "    \\op x4, x5, [x0, #32]\n"
    "    \\op x6, x7, [x0, #48]\n"
    "    \\op x8, x9, [x0, #64]\n"
    "    \\op x10, x11, [x0, #80]\n"
    "    \\op x12, x13, [x0, #96]\n"
    "    \\op x14, x15, [x0, #112]\n"
    "    \\op x16, x17, [x0, #128]\n"
    "    \\op x18, x19, [x0, #144]\n"
    "    \\op x20, x21, [x0, #160]\n"
    "    \\op x22, x23, [x0, #176]\n"
    "    \\op x24, x25, [x0, #192]\n"
    "    \\op x26, x27, [x0, #208]\n"
    "    \\op x28, x29, [x0, #224]\n"
    ".endm\n"
    ".macro rcg_vregs op\n"
    "    \\op q0, q1, [x1], #32\n"
    "    \\op q2, q3, [x1], #32\n"
    "    \\op q4, q5, [x1], #32\n"
    "    \\op q6, q7, [x1], #32\n"
    "    \\op q8, q9, [x1], #32\n"
    "    \\op q10, q11, [x1], #32\n"
    "    \\op q12, q13, [x1], #32\n"
    "    \\op q14, q15, [x1], #32\n"
    "    \\op q16, q17, [x1], #32\n"
    "    \\op q18, q19, [x1], #32\n"
    "    \\op q20, q21, [x1], #32\n"
    "    \\op q22, q23, [x1], #32\n"
    "    \\op q24, q25, [x1], #32\n"
    "    \\op q26, q27, [x1], #32\n"
    "    \\op q28, q29, [x1], #32\n"
    "    \\op q30, q31, [x1], #32\n"
    ".endm\n"
    /*
     * Stores all to the state at X0, where the caller has put X0 and X1
     * already.
     */
    ".macro rcg_save\n"
    "    rcg_gprs stp\n"
    "    add x1, x0, #288\n"
    "    rcg_vregs stp\n"
    "    mrs x1, fpsr\n"
    "    str x1, [x0, #264]\n"
    "    mrs x1, fpcr\n"
    "    str x1, [x0, #272]\n"
    ".endm\n"

    /* void rcg_run(const struct rcg_state *in, *out, const void *code) */
    "    .text\n"
    "    .balign 4\n"
    "    .global rcg_run, rcg_leave\n"
    "rcg_run:\n"
    "    stp x29, x30, [sp, #-176]!\n"
    "    stp x19, x20, [sp, #16]\n"
    "    stp x21, x22, [sp, #32]\n"
    "    stp x23, x24, [sp, #48]\n"
    "    stp x25, x26, [sp, #64]\n"
    "    stp x27, x28, [sp, #80]\n"
    "    stp d8, d9, [sp, #96]\n"
    "    stp d10, d11, [sp, #112]\n"
    "    stp d12, d13, [sp, #128]\n"
    "    stp d14, d15, [sp, #144]\n"
    "    str x1, [sp, #160]\n"
    "    mov x3, sp\n"
    "    msr tpidr_el1, x3\n"
    "    mov x30, x2\n"
    "    add x1, x0, #288\n"
    "    rcg_vregs ldp\n"
    "    ldp x1, x2, [x0, #248]\n"
    "    mov sp, x1\n"
    "    msr nzcv, x2\n"
    "    ldp x1, x2, [x0, #264]\n"
    "    msr fpsr, x1\n"
    "    msr fpcr, x2\n"
    "    rcg_gprs ldp\n"
    "    ldp x0, x1, [x0]\n"
    "    br x30\n"

    /* Where the code goes at its end. */
    "rcg_leave:\n"
    "    msr tpidr_el0, x0\n"
    "    msr contextidr_el1, x1\n"
    "    mov x0, sp\n"
    "    mrs x1, tpidr_el1\n"
    "    mov sp, x1\n"
    "    ldr x1, [x1, #160]\n"
    "    str x0, [x1, #248]\n"
    "    mrs x0, nzcv\n"
    "    str x0, [x1, #256]\n"
    "    mov x0, x1\n"
    "    mrs x1, tpidr_el0\n"
    "    str x1, [x0]\n"
    "    mrs x1, contextidr_el1\n"
    "    str x1, [x0, #8]\n"
    "    rcg_save\n"
    "    msr fpcr, xzr\n"
    "    ldp x19, x20, [sp, #16]\n"
    "    ldp x21, x22, [sp, #32]\n"
    "    ldp x23, x24, [sp, #48]\n"
    "    ldp x25, x26, [sp, #64]\n"
    "    ldp x27, x28, [sp, #80]\n"
    "    ldp d8, d9, [sp, #96]\n"
    "    ldp d10, d11, [sp, #112]\n"
    "    ldp d12, d13, [sp, #128]\n"
    "    ldp d14, d15, [sp, #144]\n"
    "    ldp x29, x30, [sp], #176\n"
    "    ret\n"

    /*
     * An exception of the code. Without a hook, notes it and goes to
     * rcg_leave, with the registers as they are.
     */
    "rcg_exception:\n"
    "    msr tpidr_el0, x0\n"
    "    msr contextidr_el1, x1\n"
    "    adrp x1, rcg_fault_hook\n"
    "    ldr x1, [x1, :lo12:rcg_fault_hook]\n"
    "    cbnz x1, 1f\n"
    "    adrp x1, rcg_esr\n"
    "    mrs x0, esr_el1\n"
    "    str x0, [x1, :lo12:rcg_esr]\n"
    "    adrp x1, rcg_elr\n"
    "    mrs x0, elr_el1\n"
    "    str x0, [x1, :lo12:rcg_elr]\n"
    "    adrp x1, rcg_far\n"
    "    mrs x0, far_el1\n"
    "    str x0, [x1, :lo12:rcg_far]\n"
    "    adr x0, rcg_leave\n"
    "    msr elr_el1, x0\n"
    "    mrs x1, contextidr_el1\n"
    "    mrs x0, tpidr_el0\n"
    "    eret\n"
    /* With one, calls it with the state, and runs the instruction again. */
    "1:\n"
    "    adrp x0, rcg_fault_state\n"
    "    add x0, x0, :lo12:rcg_fault_state\n"
    "    mrs x1, tpidr_el0\n"
    "    str x1, [x0]\n"
    "    mrs x1, contextidr_el1\n"
    "    str x1, [x0, #8]\n"
    "    str x30, [x0, #240]\n"
    "    mov x1, sp\n"
    "    str x1, [x0, #248]\n"
    "    mrs x1, spsr_el1\n"
    "    and x1, x1, #0xf0000000\n"
    "    str x1, [x0, #256]\n"
    "    rcg_save\n"
    "    adrp x1, rcg_fault_stack + 4096\n"
    "    add x1, x1, :lo12:rcg_fault_stack + 4096\n"
    "    mov sp, x1\n"
    "    mrs x1, elr_el1\n"
    "    adrp x2, rcg_elr\n"
    "    str x1, [x2, :lo12:rcg_elr]\n"
    "    mrs x1, far_el1\n"
    "    adrp x2, rcg_far\n"
    "    str x1, [x2, :lo12:rcg_far]\n"
    "    mrs x1, esr_el1\n"
    "    adrp x2, rcg_esr\n"
    "    str x1, [x2, :lo12:rcg_esr]\n"
    "    adrp x2, rcg_fault_hook\n"
    "    ldr x2, [x2, :lo12:rcg_fault_hook]\n"
    "    stp x20, x21, [sp, #-16]!\n"
    "    mrs x20, elr_el1\n"
    "    mrs x21, spsr_el1\n"
    "    msr fpcr, xzr\n"
    "    blr x2\n"
    "    cbnz w0, 2f\n"
    "    adr x20, rcg_leave\n"
    "2:\n"
    "    msr elr_el1, x20\n"
    "    msr spsr_el1, x21\n"
    "    ldp x20, x21, [sp], #16\n"
    "    adrp x0, rcg_fault_state\n"
    "    add x0, x0, :lo12:rcg_fault_state\n"
    "    add x1, x0, #288\n"
    "    rcg_vregs ldp\n"
    "    ldp x1, x2, [x0, #264]\n"
    "    msr fpsr, x1\n"
    "    msr fpcr, x2\n"
    "    ldr x1, [x0, #248]\n"
    "    mov sp, x1\n"
    "    ldr x30, [x0, #240]\n"
    "    rcg_gprs ldp\n"
    "    ldp x0, x1, [x0]\n"
    "    eret\n"

    "    .balign 2048\n"
    "rcg_vectors:\n"
    "    .rept 16\n"
    "    b rcg_exception\n"
    "    .balign 128\n"
    "    .endr\n");

void rcg_run(const struct rcg_state *in, struct rcg_state *out,
             const void *code);
extern uint32_t rcg_leave[], rcg_vectors[];

/*
 * The code that the tests write: instructions, then a jump to rcg_leave. It
 * is in pages of its own, so that writing it drops no other translated code.
 */
#define RCG_CODE_WORDS (16 * 1024)
asm("    .text\n"
    "    .balign 4096\n"
    "    .global rcg_code\n"
    "rcg_code:\n"
    "    .space 65536\n");
extern uint32_t rcg_code[RCG_CODE_WORDS];

static inline uint32_t rcg_branch_to(const uint32_t *from, const uint32_t *to)
{
    return 0x14000000 | ((to - from) & 0x3ffffff);
}

/* Makes n words of rcg_code from i on visible as code. */
static void rcg_sync_code(int i, int n)
{
    for (int at = i & ~7; at < i + n; at += 8) {
        asm volatile("dc cvau, %0\n\tdsb ish\n\tic ivau, %0"
                     : : "r"(&rcg_code[at]) : "memory");
    }
    asm volatile("dsb ish\n\tisb");
}

static void rcg_init(void)
{
    asm volatile("msr vbar_el1, %0\n\tisb" : : "r"(rcg_vectors));
}

/* Runs the code at rcg_code[i]. */
static void rcg_run_at(int i, const struct rcg_state *in,
                       struct rcg_state *out)
{
    rcg_esr = 0;
    rcg_run(in, out, &rcg_code[i]);
}

/* A hash of what a run left: 64-bit words, for speed. */
static inline uint64_t rcg_mix(uint64_t h, uint64_t v)
{
    h = (h ^ v) * 0x9e3779b97f4a7c15ull;
    return h ^ h >> 32;
}

static inline uint64_t rcg_hash_state(uint64_t h, const struct rcg_state *s)
{
    for (int i = 0; i < 30; i++) {
        h = rcg_mix(h, s->x[i]);
    }
    h = rcg_mix(h, s->sp);
    h = rcg_mix(h, s->nzcv);
    h = rcg_mix(h, s->fpsr);
    h = rcg_mix(h, s->fpcr);
    for (int i = 0; i < 32; i++) {
        h = rcg_mix(rcg_mix(h, s->v[i][0]), s->v[i][1]);
    }
    return rcg_mix(h, rcg_esr);
}

#endif /* RCG_TEST_H */
