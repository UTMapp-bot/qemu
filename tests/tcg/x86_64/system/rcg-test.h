/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * What rcg-insns and rcg-faults share: running one instruction from a
 * register and flags state set up in memory, and catching exceptions.
 *
 * Each case is an instruction that target/i386/tcg/rcg-gen.py writes out
 * with RCG_CASE(), from the same tables it makes RCG's gadgets from. A
 * case's functions load every register, RSP included, and the flags from
 * rcg_in, run the instruction, and store them all to rcg_out, with the
 * results of SETcc for every condition. They keep the caller's registers.
 *
 * The data the instructions use is at fixed addresses, mapped one to one by
 * boot.S, so that addresses in what the tests compare do not move with the
 * test binary's layout. rcg-gen.py reads them from the defines below.
 */

#ifndef RCG_TEST_H
#define RCG_TEST_H

#include <minilib.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../../multiarch/system/rcg-common.h"

/*
 * The memory operand's 64 bytes, and the stack's, 64 bytes on each side of
 * where RSP starts. rcg-gen.py places each case's memory operand and RSP in
 * them. They are above the test binary, which rcg_init() checks, and below
 * rcg-faults' pages.
 *
 * RCG_MEM is also rcg_mem, which the cases' RIP-relative operands name. The
 * linker's command line in meson.build defines it: defined here, it would be
 * absolute, and the assembler would make [rip+rcg_mem] RIP plus its address.
 */
#define RCG_MEM 0x3000000
#define RCG_MEM_SIZE 64
#define RCG_STACK 0x3001000
#define RCG_STACK_SIZE 64

/*
 * rcg_init() maps the 2 MiB from RCG_HI, above 4 GiB, to the 2 MiB from
 * RCG_MEM. Most cases of 64-bit code reach their memory operand and stack
 * through RCG_HI, so that an address computed in 32 bits lands elsewhere.
 */
#define RCG_HI 0x100000000

/* Where a branch in rcg-faults finds its target, if not in a register. */
#define RCG_TARGET_MEM 0x10
#define RCG_TARGET_STACK 0x11

/* What the cases with a segment override find in FS's and GS's bases. */
#define RCG_FS_BASE 0x1000
#define RCG_GS_BASE 0x2000

/*
 * With RCG_SEGMENTS, the stack segment's base in the cases of 32-bit code,
 * which is 0 otherwise.
 */
#define RCG_SS_BASE 0x4000

/* The arithmetic flags: CF, PF, AF, ZF, SF and OF. */
#define RCG_FLAGS 0x8d5ul

#define R_ESP 4
#define R_EBP 5

#ifdef __i386__
#define RCG_NB_REGS 8
#else
#define RCG_NB_REGS 16
#endif
typedef unsigned long rcg_reg;

/*
 * The registers, the flags, SETcc's result for each condition, XMM0 to
 * XMM3, as two 64-bit halves each, MXCSR, and bits 128 to 255 of YMM0 to
 * YMM3, the same way.
 */
struct rcg_state {
    rcg_reg r[RCG_NB_REGS];
    rcg_reg flags;
    uint8_t cc[16];
    uint64_t x[4][2] __attribute__((aligned(8)));
    uint32_t mxcsr;
    uint64_t y[4][2] __attribute__((aligned(8)));
};

/* Where rcg_enter and rcg_leave find x, mxcsr and y. */
#ifdef __i386__
_Static_assert(offsetof(struct rcg_state, cc) == 36, "cc moved");
_Static_assert(offsetof(struct rcg_state, x) == 56, "x moved");
_Static_assert(offsetof(struct rcg_state, mxcsr) == 120, "mxcsr moved");
#else
_Static_assert(offsetof(struct rcg_state, x) == 152, "x moved");
_Static_assert(offsetof(struct rcg_state, mxcsr) == 216, "mxcsr moved");
_Static_assert(offsetof(struct rcg_state, y) == 224, "y moved");
#endif

/*
 * A case's xmm: 0 if it uses no XMM register, 1 if it uses XMM0 to XMM3
 * with the integer values, or one of these with floating-point values in
 * their lanes, doubles or floats, and MXCSR from the start.
 */
#define RCG_XMM_F64 2
#define RCG_XMM_F32 3
/*
 * The same with normal values only, from rcg_f64n and rcg_f32n, so that
 * every lane of a packed operand can take the host's FPU in the gadgets.
 */
#define RCG_XMM_F64N 4
#define RCG_XMM_F32N 5

struct rcg_state rcg_in, rcg_out, rcg_host;

/*
 * What a case's _sub function compares with 1 before the instruction, and
 * its _adc function adds 1 to.
 */
rcg_reg rcg_sub_in;

/*
 * A case, as rcg-gen.py describes it. fn runs the instruction from the
 * flags in rcg_in, fn_sub from the state a CMP leaves (see rcg_starts), and
 * fn_adc and fn_stc, which only rcg-faults has, from the states an ADC and
 * an STC leave; insn, insn_sub, insn_adc and insn_stc are where the
 * instruction is in each, and end, end_sub, end_adc and end_stc where it
 * ends.
 *
 * The registers a and b take the values tested (b may be the memory
 * operand instead, mem), and base and index make the memory operand's
 * address, with base_value and index_value. The memory operand is at
 * operand, and RSP starts at rsp. stack says the instruction uses the
 * stack. moved is the register rcg-faults moves across a page boundary,
 * and writes says that the access there writes memory. target is where
 * rcg-faults puts the address of the instruction's end for a branch: a
 * register, RCG_TARGET_MEM (the memory operand) or RCG_TARGET_STACK (the
 * top of the stack). -1 is no register. xmm says that the case uses XMM0
 * to XMM3 (see RCG_XMM_F64), which rcg-insns then compares too. aligned
 * says that its access must be on a 16-byte boundary, or a 32-byte one for
 * a 32-byte access, for rcg-faults, and store_offset is the byte of XMM2
 * where a store starts, also for rcg-faults. ymm says that the case uses
 * YMM0 to YMM3 too, whose bits 128 to 255 the tests then compare. In
 * rcg-faults, a case may be two instructions either of which may fault:
 * fn_first runs the first alone, from insn_first to end_first. NULL if not.
 */
struct rcg_case {
    const char *name;
    void (*fn)(void);
    const char *insn, *end;
    void (*fn_sub)(void);
    const char *insn_sub, *end_sub;
    void (*fn_adc)(void);
    const char *insn_adc, *end_adc;
    void (*fn_stc)(void);
    const char *insn_stc, *end_stc;
    int width;
    int a, b;
    bool mem;
    int base, index;
    uint64_t base_value;
    int64_t index_value;
    bool stack;
    bool writes;
    uint64_t operand, rsp;
    int moved;
    int target;
    uint8_t xmm;
    bool aligned;
    uint8_t store_offset;
    bool ymm;
    void (*fn_first)(void);
    const char *insn_first, *end_first;
};

#ifdef __i386__
#include "../../i386/system/rcg-machine.h"
#else
#include "rcg-machine.h"
#endif

/* 64 bits of lanes for case c: value k, then for floats k + 7. */
static inline uint64_t rcg_fp_bits(const struct rcg_case *c, int k)
{
    bool normal = c->xmm >= RCG_XMM_F64N;
    const uint32_t *f32 = normal ? rcg_f32n : rcg_f32;

    if (c->xmm == RCG_XMM_F64 || c->xmm == RCG_XMM_F64N) {
        return (normal ? rcg_f64n : rcg_f64)[k % RCG_NB_VALUES];
    }
    return f32[k % RCG_NB_VALUES] |
           (uint64_t)f32[(k + 7) % RCG_NB_VALUES] << 32;
}

/*
 * The states each case starts from. The first two load the flags with
 * POPF, the arithmetic ones clear and then set, which leaves CC_OP_EFLAGS.
 * The rest then compare sub_in with 1, leaving a SUB state with cc_dst,
 * cc_src and the first operand live. That shows when an instruction that
 * should leave the flags alone does not. The values give a borrow (CF and
 * SF), a signed overflow (OF) and equality (ZF). adc instead adds 1 to
 * sub_in with ADC (see RCG_ADC_CASE()), and stc instead sets CF with STC
 * (see RCG_STC_CASE()); only rcg-faults has these two. fp says that only
 * the cases with floating-point values start from it.
 */
struct rcg_start {
    uint64_t flags;
    bool sub;
    uint64_t sub_in;
    bool adc;
    uint32_t mxcsr;
    bool fp;
    bool stc;
};

/*
 * For the cases with floating-point values, each start also loads MXCSR:
 * the default; with PE set, as it nearly always is once a program runs;
 * then with PE and each of FZ, rounding down, DAZ and rounding up; and
 * with all six exception flags set, from which the gadgets also take the
 * fast path, and which they must leave set.
 */
static const struct rcg_start rcg_starts[] = {
    { 0x2, false, 0, false, 0x1f80 },
    { 0x2 | RCG_FLAGS, false, 0, false, 0x1fa0 },
    { 0x2, true, 0, false, 0x9fa0 },
    { 0x2, true, 0x8000000000000000ull, false, 0x3fa0 },
    { 0x2, true, 1, false, 0x1fe0 },
    { 0x2, true, 0x8000000000000000ull, false, 0x5fa0, true },
    { 0x2, true, 1, false, 0x1fbf, true },
};
#define RCG_NB_STARTS (sizeof(rcg_starts) / sizeof(rcg_starts[0]))

/* Runs case c from the start s, set up with rcg_setup(). */
static inline void rcg_run(const struct rcg_case *c, const struct rcg_start *s)
{
    (s->stc ? c->fn_stc : s->adc ? c->fn_adc : s->sub ? c->fn_sub :
     c->fn)();
}

/* The address of the start of the instructions rcg_run() runs. */
static inline uint64_t rcg_insn_addr(const struct rcg_case *c,
                                     const struct rcg_start *s)
{
    return (uintptr_t)(s->stc ? c->insn_stc : s->adc ? c->insn_adc :
                      s->sub ? c->insn_sub : c->insn);
}

/* The address of the end of the instructions rcg_run() runs. */
static inline uint64_t rcg_insn_end(const struct rcg_case *c,
                                    const struct rcg_start *s)
{
    return (uintptr_t)(s->stc ? c->end_stc : s->adc ? c->end_adc :
                      s->sub ? c->end_sub : c->end);
}

/*
 * Stores the floating-point values for y at addr, for case c's memory
 * operand: 16 bytes, of which a scalar case reads the first 4 or 8.
 */
static inline void rcg_store_fp(const struct rcg_case *c, uint64_t addr,
                                uint64_t y)
{
    int j = rcg_value_index(y);

    rcg_store64(addr, rcg_fp_bits(c, j));
    rcg_store64(addr + 8, rcg_fp_bits(c, j + 9));
}

/*
 * Sets rcg_in up for case c with the values x (for a) and y (for b, the
 * memory operand or the top of the stack) and the start s, the memory
 * around the operand and the stack included. Every other register gets a
 * different value, so that a write to one shows.
 */
static inline void rcg_setup(const struct rcg_case *c, uint64_t x, uint64_t y,
                             const struct rcg_start *s)
{
    for (int i = 0; i < RCG_NB_REGS; i++) {
        rcg_in.r[i] = 0x1111111111111111ull * (i + 1) ^ 0x8040201008040201ull;
    }
    rcg_in.r[R_ESP] = c->rsp;
    for (int i = 0; i < 4; i++) {
        rcg_in.x[i][0] = x ^ 0x0101010101010101ull * (i + 1);
        rcg_in.x[i][1] = y ^ 0x1010101010101010ull * (i + 1);
    }
    rcg_in.mxcsr = 0x1f80;
    if (c->xmm >= RCG_XMM_F64) {
        /*
         * XMM1's low lane takes x's value, and XMM2's and the memory
         * operand's take y's, XMM2's three entries later in the table, so
         * that the cases take every pair.
         */
        int i = rcg_value_index(x), j = rcg_value_index(y);

        for (int n = 0; n < 4; n++) {
            rcg_in.x[n][0] = rcg_fp_bits(c, (n & 1 ? i : j) + n / 2 * 3);
            rcg_in.x[n][1] = rcg_fp_bits(c, (n & 1 ? j : i) + 5);
        }
        rcg_in.mxcsr = s->mxcsr;
    }
    /*
     * The upper half of each of YMM0 to YMM3 is the next XMM register's,
     * its 8-byte halves swapped.
     */
    for (int n = 0; n < 4; n++) {
        rcg_in.y[n][0] = rcg_in.x[(n + 1) % 4][1];
        rcg_in.y[n][1] = rcg_in.x[(n + 1) % 4][0];
    }
    rcg_in.flags = s->flags;
    rcg_sub_in = s->sub_in;
    if (sizeof(rcg_reg) == 4) {
        /* The most negative number is one of 32 bits then. */
        rcg_sub_in |= s->sub_in >> 32;
    }
    rcg_fill(RCG_MEM, RCG_MEM_SIZE, 0x5a);
    rcg_fill(RCG_STACK - RCG_STACK_SIZE, 2 * RCG_STACK_SIZE, 0xa5);

    if (c->mem && c->xmm >= RCG_XMM_F64) {
        rcg_store_fp(c, c->operand, y);
    } else if (c->mem) {
        rcg_store64(c->operand, y);
    }
    if (c->stack) {
        rcg_store64(c->rsp, y);
    }
    if (c->b >= 0) {
        rcg_in.r[c->b] = y;
    }
    if (c->a >= 0) {
        rcg_in.r[c->a] = x;
    }
    if (c->base >= 0) {
        rcg_in.r[c->base] = c->base_value;
    }
    if (c->index >= 0) {
        rcg_in.r[c->index] = c->index_value;
    }
#ifdef RCG_SEGMENTS
    /* Offsets in the stack segment, as is a base in RBP. */
    rcg_in.r[R_ESP] -= RCG_SS_BASE;
    if (c->base == R_EBP) {
        rcg_in.r[R_EBP] -= RCG_SS_BASE;
    }
#endif
}

/* Sets the machine up for the cases: exceptions, segments, SSE and AVX. */
#define RCG_MACHINE_INIT
#ifdef __i386__
#include "../../i386/system/rcg-machine.h"
#else
#include "rcg-machine.h"
#endif

#endif /* RCG_TEST_H */
