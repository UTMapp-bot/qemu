/*
 * hvdbt: x87 instructions
 *
 * Copyright (c) 2026 nfzerox
 *
 * SPDX-License-Identifier: MIT
 *
 * The work is done by helper_x87() in runtime/x87.c.  The block moves the
 * memory operand, since a helper must not access memory of the guest.  A few
 * loads and stores that all code has a lot of are emitted.
 */
#include "qemu/osdep.h"
#include "translate.h"
#include "x87.h"

static void call_helper(const Insn *in, uint32_t op)
{
    movimm(S2, op);
    emit_address(S3, in->rip);
    call_stub(HELPER_X87);
}

/* If the helper could not do it.  Nothing has changed then. */
static void check_done(void)
{
    cbz(0, 0, S2, 2);
    emit_fallback();
}

/* The bytes of the memory operand, 0 if there is no such instruction */
static int operand_size(int esc, int reg, bool *store)
{
    /* D9, DB, DD and DF.  The others have one size, and only load. */
    static const uint8_t sizes[4][8] = {
        { 4, 0, 4, 4, X87_ENV_SIZE, 2, X87_ENV_SIZE, 2 },
        { 4, 4, 4, 4, 0, 10, 0, 10 },
        { 8, 8, 8, 8, X87_FULL_SIZE, 0, X87_FULL_SIZE, 2 },
        { 2, 2, 2, 2, 10, 8, 10, 8 },
    };
    static const uint8_t stores[4] = { 0xcc, 0x8e, 0xce, 0xce };

    *store = esc & 1 && (stores[esc >> 1] >> reg & 1);
    return esc & 1 ? sizes[esc >> 1][reg] : esc == 4 ? 8 : esc == 6 ? 2 : 4;
}

/* Between the guest at @base and the scratch page */
static void copy_image(bool to_guest, int base, int size)
{
    add_imm_sh(1, 0, 0, S5, R_WINDOW, WINDOW_SCRATCH >> 12, 1);
    for (int at = 0; at < size; at += 8) {
        int n = MIN(size - at, 8);
        Addr guest = { .base = base, .imm = at };
        Addr scratch = { .base = S5, .imm = X87_IMAGE + at };

        ldst(1, n, S0, to_guest ? scratch : guest);
        ldst(0, n, S0, to_guest ? guest : scratch);
    }
}

/* The number of a segment, as in HvdbtCpu.sel */
static uint32_t operand_segment(const Insn *in)
{
    return in->seg ? 3 + in->seg :
           !in->no_base && (in->base == 4 || in->base == 5) ? 2 : 3;
}

/* S4 has the linear address of the operand.  FDP is the one in the segment. */
static void remove_segment_base(const Insn *in)
{
    if (in->seg) {
        add_reg(!tr_compat, 1, 0, S4, S4, in->seg == 1 ? R_FSBASE : R_GSBASE,
                0);
    }
}

static void emit_memory(const Insn *in)
{
    int esc = in->sub, reg = in->opc >> 3 & 7, size, base;
    uint32_t op = esc << 8 | in->opc;
    bool store;

    size = operand_size(esc, reg, &store);
    if (!size) {
        emit_fallback();
        return;
    }

    op |= operand_segment(in) << X87_SEG_SHIFT;
    base = addr_reg(in);
    mov_reg(1, S4, base);
    if (!store) {
        if (size > 10) {
            copy_image(false, base, size);
        } else if (size == 10) {
            ldst(1, 8, S0, (Addr) { .base = base });
            ldst(1, 2, S1, (Addr) { .base = base, .imm = 8 });
        } else {
            ldst(1, size, S0, (Addr) { .base = base });
        }
        remove_segment_base(in);
        call_helper(in, op);
        check_done();
        return;
    }

    call_helper(in, op);
    check_done();
    if (size > 10) {
        copy_image(true, S4, size);
        movimm(S2, X87_COMMIT | (size == X87_FULL_SIZE ? X87_FULL : 0));
        call_stub(HELPER_X87);
        return;
    }
    if (size == 10) {
        ldst(0, 8, S0, (Addr) { .base = S4 });
        ldst(0, 2, S1, (Addr) { .base = S4, .imm = 8 });
    } else {
        ldst(0, size, S0, (Addr) { .base = S4 });
    }
    /* TOP, tags and FSW */
    ldst(0, 4, S3, CPU_FIELD(fp_top));
    if (size == 2 && reg == 7) {
        return;                                 /* FNSTCW and FNSTSW */
    }
    remove_segment_base(in);
    movimm(S0, op & 0x7ff);
    ldst(0, 2, S0, CPU_FIELD(fop));
    emit_address(S0, in->rip);
    ldst(0, 8, S0, CPU_FIELD(fip));
    ldst(0, 8, S4, CPU_FIELD(fdp));
    ldst(1, 2, S0, CPU_FIELD(sel[1]));
    ldst(0, 2, S0, CPU_FIELD(fcs));
    ldst(1, 2, S0, CPU_FIELD(sel[operand_segment(in)]));
    ldst(0, 2, S0, CPU_FIELD(fds));
}

void emit_x87(const Insn *in)
{
    emit_check_fpu();
    if (in->sub == 8) {
        call_helper(in, X87_FWAIT);
        check_done();
    } else if (in->opc < 0xc0) {
        emit_memory(in);
    } else {
        call_helper(in, in->sub << 8 | in->opc);
        check_done();
        if (in->sub == 7 && in->opc == 0xe0) {
            bfi(1, 0, S0, 0, 16);               /* FNSTSW AX */
        }
    }
}
