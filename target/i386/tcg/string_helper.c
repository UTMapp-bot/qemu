/*
 * x86 REP MOVS and REP STOS, a page at a time, for TCTI
 *
 * The translator runs a repeated string instruction one element per trip
 * around a loop, with a softmmu access for each element. For REP MOVSB, which
 * is how Linux copies to and from user space on any CPU with ERMS, that is a
 * full trip per byte. These helpers do the same work with memmove() and
 * memset() on host memory, as much of a page as both sides allow at a time.
 *
 * The approach is that of the Arm FEAT_MOPS helpers (copy_step and set_step in
 * target/arm/tcg/helper-a64.c), which are architected memcpy and memset with
 * the same need to be interruptible and restartable part way through:
 *
 * - The bulk path asks tlb_vaddr_to_host() for host memory, which never
 *   faults: it answers only for plain RAM already in the TLB, and not for I/O,
 *   watchpoints or clean code pages.
 * - Anything else moves one element through the ordinary softmmu accessors,
 *   which fill the TLB, fault precisely, fire watchpoints, and invalidate the
 *   TBs of a code page written to. The next step then usually finds host
 *   memory.
 * - RCX, RSI and RDI are written back after every step, so a fault restarts
 *   the instruction exactly where it stopped, as hardware does.
 * - As on hardware, other CPUs may see the stores of one instruction in any
 *   order, but not before the stores of earlier instructions; and later loads
 *   are not made before its loads.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "cpu.h"
#include "exec/helper-proto.h"
#include "exec/cpu-common.h"
#include "exec/target_page.h"
#include "accel/tcg/cpu-ldst.h"
#include "accel/tcg/probe.h"
#include "helper-tcg.h"

/*
 * How much one call may move before handing back to the main loop, so that a
 * REP over gigabytes still lets interrupts in. Pending ones are checked after
 * every step as well; this bounds the case where none arrive.
 */
#define REP_BULK_BUDGET (1 * MiB)

/* Bytes from addr to the end of its page. */
static uint64_t page_room(vaddr addr)
{
    return TARGET_PAGE_SIZE - (addr & ~TARGET_PAGE_MASK);
}

static uint64_t load_element(CPUX86State *env, vaddr addr, MemOp ot,
                             int mmu_idx, uintptr_t ra)
{
    switch (ot) {
    case MO_8:
        return cpu_ldub_mmuidx_ra(env, addr, mmu_idx, ra);
    case MO_16:
        return cpu_lduw_le_mmuidx_ra(env, addr, mmu_idx, ra);
    case MO_32:
        return cpu_ldl_le_mmuidx_ra(env, addr, mmu_idx, ra);
    default:
        return cpu_ldq_le_mmuidx_ra(env, addr, mmu_idx, ra);
    }
}

static void store_element(CPUX86State *env, vaddr addr, uint64_t value,
                          MemOp ot, int mmu_idx, uintptr_t ra)
{
    switch (ot) {
    case MO_8:
        cpu_stb_mmuidx_ra(env, addr, value, mmu_idx, ra);
        break;
    case MO_16:
        cpu_stw_le_mmuidx_ra(env, addr, value, mmu_idx, ra);
        break;
    case MO_32:
        cpu_stl_le_mmuidx_ra(env, addr, value, mmu_idx, ra);
        break;
    default:
        cpu_stq_le_mmuidx_ra(env, addr, value, mmu_idx, ra);
        break;
    }
}

/* Fills host memory with count elements of value. */
static void fill_host(uint8_t *mem, uint64_t value, MemOp ot, uint64_t count)
{
    const uint64_t bytes = count << ot;
    uint8_t byte = value;

    /* Every byte the same, which covers zeroing: memset does it all. */
    if (value == byte * (UINT64_MAX / 0xff >> (64 - (8 << ot)))) {
        memset(mem, byte, bytes);
        return;
    }

    for (uint64_t at = 0; at < bytes; at += 1 << ot) {
        switch (ot) {
        case MO_16:
            stw_le_p(mem + at, value);
            break;
        case MO_32:
            stl_le_p(mem + at, value);
            break;
        default:
            stq_le_p(mem + at, value);
            break;
        }
    }
}

/* RCX, RSI or RDI: the bits of it that the address size leaves. */
static uint64_t rep_reg(CPUX86State *env, uint32_t desc, int reg)
{
    target_ulong value = env->regs[reg];

    return desc & REP_BULK_A32 ? (uint32_t)value : value;
}

/* Where the element at RSI in segment seg, or at RDI in ES, is. */
static vaddr rep_address(CPUX86State *env, uint32_t desc, int seg, int reg)
{
    const vaddr offset = rep_reg(env, desc, reg);

    if (!(env->hflags & HF_CS64_MASK)) {
        return (uint32_t)(env->segs[seg].base + offset);
    }
    /* In 64-bit code only FS and GS have a base. */
    return seg >= R_FS ? env->segs[seg].base + offset : offset;
}

/*
 * How many of the RCX elements a step may take from or to addr, which is where
 * RSI or RDI is: those that end on its page, and before the offset wraps at
 * 4 GiB with a 32-bit address size.
 */
static uint64_t rep_room(CPUX86State *env, uint32_t desc, int reg, vaddr addr,
                         MemOp ot)
{
    uint64_t room = page_room(addr);

    if (desc & REP_BULK_A32) {
        room = MIN(room, 4 * GiB - rep_reg(env, desc, reg));
    }
    return MIN(room >> ot, rep_reg(env, desc, R_ECX));
}

/*
 * Moves RCX, RSI and RDI on by count elements. With a 32-bit address size the
 * offsets wrap at 4 GiB, and the upper half of the registers becomes 0, as in
 * gen_op_add_reg().
 */
static void advance(CPUX86State *env, uint32_t desc, uint64_t count, MemOp ot,
                    bool source)
{
    env->regs[R_ECX] = rep_reg(env, desc, R_ECX) - count;
    env->regs[R_EDI] += count << ot;
    env->regs[R_EDI] = rep_reg(env, desc, R_EDI);
    if (source) {
        env->regs[R_ESI] += count << ot;
        env->regs[R_ESI] = rep_reg(env, desc, R_ESI);
    }
}

/*
 * REP MOVS with a 32-bit or 64-bit address size, forwards; desc is made of
 * REP_BULK_* fields.
 *
 * Returns REP_BULK_DONE once RCX is zero, REP_BULK_YIELD to have the
 * instruction re-executed from the main loop with what is left, and
 * REP_BULK_SLOW, without having done anything, for a backwards copy, which the
 * translator's loop does instead.
 */
uint32_t HELPER(rep_movs)(CPUX86State *env, uint32_t desc)
{
    const uintptr_t ra = GETPC();
    const MemOp ot = extract32(desc, REP_BULK_OT, 2);
    const int mmu_idx = extract32(desc, REP_BULK_MMU_IDX, 8);
    const int src_seg = extract32(desc, REP_BULK_SEG, 3);
    uint64_t budget = REP_BULK_BUDGET;

    if (env->df != 1) {
        return REP_BULK_SLOW;
    }
    /* Order what follows after the guest's accesses before it. */
    smp_mb();

    while (rep_reg(env, desc, R_ECX) != 0) {
        const vaddr src = rep_address(env, desc, src_seg, R_ESI);
        const vaddr dst = rep_address(env, desc, R_ES, R_EDI);
        uint64_t count = MIN(rep_room(env, desc, R_ESI, src, ot),
                             rep_room(env, desc, R_EDI, dst, ot));
        uint8_t *rmem = NULL;
        uint8_t *wmem = NULL;

        /* An element straddling a page on either side goes the slow way. */
        if (count != 0) {
            rmem = tlb_vaddr_to_host(env, src, MMU_DATA_LOAD, mmu_idx);
        }
        /* This sets the dirty bit in the page table: only if we will write. */
        if (rmem) {
            wmem = tlb_vaddr_to_host(env, dst, MMU_DATA_STORE, mmu_idx);
        }

        if (unlikely(!rmem || !wmem)) {
            store_element(env, dst, load_element(env, src, ot, mmu_idx, ra),
                          ot, mmu_idx, ra);
            advance(env, desc, 1, ot, true);
            budget -= MIN(budget, 1 << ot);
        } else {
            /*
             * A forward REP MOVS onto a destination just above its source
             * repeats a pattern, element by element, where memmove() would
             * copy the original. Steps no longer than the distance between
             * them give exactly the element-by-element result. Compared as
             * host pointers, since two guest addresses can be the same page.
             */
            if (wmem > rmem && (uint64_t)(wmem - rmem) < count << ot) {
                count = MAX((uint64_t)(wmem - rmem) >> ot, 1);
            }

            memmove(wmem, rmem, count << ot);
            advance(env, desc, count, ot, true);
            budget -= MIN(budget, count << ot);
        }

        if (env->regs[R_ECX] != 0 &&
            (budget == 0 || cpu_loop_exit_requested(env_cpu(env)))) {
            break;
        }
    }

    /* And the loads before the guest's next ones. */
    smp_rmb();
    return env->regs[R_ECX] ? REP_BULK_YIELD : REP_BULK_DONE;
}

/* REP STOS, as helper_rep_movs. */
uint32_t HELPER(rep_stos)(CPUX86State *env, uint32_t desc)
{
    const uintptr_t ra = GETPC();
    const MemOp ot = extract32(desc, REP_BULK_OT, 2);
    const int mmu_idx = extract32(desc, REP_BULK_MMU_IDX, 8);
    const uint64_t value = env->regs[R_EAX] & MAKE_64BIT_MASK(0, 8 << ot);
    uint64_t budget = REP_BULK_BUDGET;

    if (env->df != 1) {
        return REP_BULK_SLOW;
    }
    /* Order the stores after the guest's accesses before them. */
    smp_mb_release();

    while (rep_reg(env, desc, R_ECX) != 0) {
        const vaddr dst = rep_address(env, desc, R_ES, R_EDI);
        uint64_t count = rep_room(env, desc, R_EDI, dst, ot);
        uint8_t *wmem = NULL;

        if (count != 0) {
            wmem = tlb_vaddr_to_host(env, dst, MMU_DATA_STORE, mmu_idx);
        }

        if (unlikely(!wmem)) {
            store_element(env, dst, value, ot, mmu_idx, ra);
            advance(env, desc, 1, ot, false);
            budget -= MIN(budget, 1 << ot);
        } else {
            fill_host(wmem, value, ot, count);
            advance(env, desc, count, ot, false);
            budget -= MIN(budget, count << ot);
        }

        if (env->regs[R_ECX] != 0 &&
            (budget == 0 || cpu_loop_exit_requested(env_cpu(env)))) {
            return REP_BULK_YIELD;
        }
    }

    return REP_BULK_DONE;
}
