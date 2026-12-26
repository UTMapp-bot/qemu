/*
 * hvdbt: instructions of operating systems
 *
 * Copyright (c) 2026 nfzerox
 *
 * SPDX-License-Identifier: MIT
 *
 * Most are a request to the monitor.  What only needs the pages at
 * HVDBT_WINDOW is done here.  The mode of the block decides which code is
 * emitted, but nothing depends on that: code for CPL 0 finds no KernelPage if
 * it is executed at CPL 3.
 */
#include "qemu/osdep.h"
#include "translate.h"

/* Request with a 16-bit operand in @reg */
static void load_selector(const Insn *in, int reg)
{
    if (in->rm_reg) {
        ubfx(0, reg, in->rm, 0, 16);
    } else {
        ldst(1, 2, reg, addr_prepare(in, 2));
    }
}

static void store_selector(const Insn *in, int reg)
{
    if (in->rm_reg) {
        gpr_write(in->rm, in->sz, false, reg);
    } else {
        ldst(0, 2, reg, addr_prepare(in, 2));
    }
}

/* cpu_get_tsc() of QEMU: nanoseconds of a clock that has not been adjusted */
static void emit_rdtsc(const Insn *in)
{
    if (tr_mode & MODE_TSD) {
        svc(SVC_GP);
        return;
    }
    if (in->op == OP_RDTSCP) {
        E(0xd503399f);                          /* dsb ishld */
    }
    E(0xd5033fdf);                              /* isb */
    E(0xd53be040 | S0);                         /* mrs S0, cntvct_el0 */
    ldst(1, 8, S1, CLOCK_FIELD(counter_offset));
    add_reg(1, 0, 0, S0, S0, S1, 0);
    movimm(S1, 125);
    mul(1, S0, S0, S1);
    movimm(S1, 3);
    udiv(1, S0, S0, S1);
    ldst(1, 8, S1, CLOCK_FIELD(tsc_offset));
    add_reg(1, 0, 0, S0, S0, S1, 0);
    mov_reg(0, 0, S0);
    lsr_imm(1, 2, S0, 32);
    if (in->op == OP_RDTSCP) {
        ldst(1, 4, 1, CLOCK_FIELD(tsc_aux));
    }
}

/* Opens the gate, and holds interrupts back for one more instruction. */
static void emit_sti(const Insn *in)
{
    uint32_t *already, *quiet;

    if (tr_user) {
        svc_next(SVC_STI, in);
        return;
    }
    ldst(1, 8, S0, KERNEL_FIELD(rflags));
    already = tr_cc;
    tbz(1, S0, 9, 0);
    ldst(1, 8, S2, KERNEL_FIELD(irq_waiting));
    quiet = tr_cc;
    cbz(0, 1, S2, 0);
    svc_next(SVC_STI, in);
    patch(quiet);
    emit_address(S1, in->next);
    ldst(0, 8, S1, KERNEL_FIELD(shadow_rip));
    movimm(S1, 0x200);
    logic_reg(1, 1, 0, S0, S0, S1);
    ldst(0, 8, S0, KERNEL_FIELD(rflags));
    patch(already);
}

/* Windows does this several times for each system call. */
static void emit_write_cr8(const Insn *in)
{
    uint32_t *reserved, *higher, *quiet;

    lsr_imm(1, S0, in->rm, 4);
    reserved = tr_cc;
    cbz(1, 1, S0, 0);
    ldst(1, 8, S0, KERNEL_FIELD(tpr));
    ldst(0, 8, in->rm, KERNEL_FIELD(tpr));
    add_reg(1, 1, 0, S0, in->rm, S0, 0);
    higher = tr_cc;
    tbz(0, S0, 63, 0);
    ldst(1, 8, S0, KERNEL_FIELD(irq_below_tpr));
    quiet = tr_cc;
    cbz(0, 1, S0, 0);
    patch(reserved);
    movimm(S0, 8);
    mov_reg(1, S1, in->rm);
    svc_next(SVC_CR_WRITE, in);
    patch(higher);
    patch(quiet);
}

static void emit_mov_cr(const Insn *in)
{
    if (tr_user) {
        svc(SVC_GP);
    } else if (in->reg == 8 && in->to_reg) {
        ldst(1, 8, in->rm, KERNEL_FIELD(tpr));
    } else if (in->reg == 8) {
        emit_write_cr8(in);
    } else if (!in->to_reg) {
        movimm(S0, in->reg);
        mov_reg(1, S1, in->rm);
        svc_next(SVC_CR_WRITE, in);
    } else if (in->reg == 0) {
        ldst(1, 8, in->rm, KERNEL_FIELD(cr0));
    } else if (in->reg == 2) {
        ldst(1, 8, in->rm, KERNEL_FIELD(cr2));
    } else if (in->reg == 3) {
        ldst(1, 8, in->rm, KERNEL_FIELD(cr3));
    } else if (in->reg == 4) {
        ldst(1, 8, in->rm, KERNEL_FIELD(cr4));
    } else {
        svc(SVC_UD);
    }
}

/* LGDT, LIDT, SGDT and SIDT */
static void emit_table(const Insn *in)
{
    int base, size = tr_compat ? 4 : 8;

    if (in->sub <= 1) {
        if (tr_user) {
            svc(SVC_GP);
            return;
        }
        base = addr_reg(in);
        ldst(1, 2, S1, (Addr) { .base = base });
        ldst(1, size, S0, (Addr) { .base = base, .imm = 2 });
        movimm(S2, in->sub);
        svc(SVC_TABLE_LOAD);
        return;
    }
    movimm(S2, in->sub - 2);
    svc(SVC_TABLE_READ);
    /* The second access first: the operand may go on in the next page. */
    base = addr_reg(in);
    ldst(0, size, S0, (Addr) { .base = base, .imm = 2 });
    ldst(0, 2, S1, (Addr) { .base = base });
}

/* LTR, STR, LLDT, SLDT, VERR, VERW, LAR and LSL */
static void emit_sysseg(const Insn *in)
{
    uint32_t *invalid;

    switch (in->sub) {
    case 0:
    case 2:
        if (tr_user) {
            svc(SVC_GP);
            break;
        }
        load_selector(in, S0);
        movimm(S1, in->sub >> 1);
        svc(SVC_SYSSEG_LOAD);
        break;
    case 1:
    case 3:
        movimm(S1, in->sub >> 1);
        svc(SVC_SYSSEG_READ);
        store_selector(in, S0);
        break;
    default:
        load_selector(in, S0);
        movimm(S1, in->sub - 4);
        svc(SVC_SEG_QUERY);
        mrs_nzcv(S2);
        bfi(0, S2, S0, 30, 1);
        msr_nzcv(S2);
        if (in->sub >= 6) {
            invalid = tr_cc;
            cbz(0, 0, S0, 0);
            gpr_write(in->reg, in->sz, false, S1);
            patch(invalid);
        }
        break;
    }
}

static void emit_mov_seg(const Insn *in)
{
    if (in->pop_seg) {
        ldst(1, 2, S1, (Addr) { .base = 4 });
        movimm(S0, in->sub | in->sz << 8);
        svc_next(SVC_SEG_LOAD, in);
    } else if (in->to_reg) {
        if (tr_user || in->sub == 1 || in->sub == 2) {
            movimm(S0, in->sub);
            svc(SVC_SEG_READ);
        } else {
            ldst(1, 2, S0, KERNEL_FIELD(sel[in->sub]));
        }
        store_selector(in, S0);
    } else {
        load_selector(in, S1);
        movimm(S0, in->sub);
        svc_next(SVC_SEG_LOAD, in);
    }
}

static void emit_far(const Insn *in)
{
    if (in->has_imm) {
        movimm(S0, in->imm);
        movimm(S1, in->disp);
    } else if (in->sub) {
        int base = addr_reg(in);

        ldst(1, in->sz, S0, (Addr) { .base = base });
        ldst(1, 2, S1, (Addr) { .base = base, .imm = in->sz });
    }
    movimm(S2, (uint64_t)in->sub | (uint64_t)in->sz << 8 |
               (uint64_t)(in->has_imm ? 0 : in->imm) << 16);
    svc_next(SVC_FAR, in);
}

static void emit_port(const Insn *in)
{
    if (in->has_imm) {
        movimm(S0, in->imm & 0xff);
    } else {
        ubfx(0, S0, 2, 0, 16);
    }
    movimm(S1, in->sz);
    if (in->op == OP_IN) {
        svc(SVC_IN);
        gpr_write(0, in->sz, false, S0);
    } else {
        mov_reg(1, S2, 0);
        svc(SVC_OUT);
    }
}

static void emit_fsgsbase(const Insn *in)
{
    int base = in->sub & 1 ? R_GSBASE : R_FSBASE, sf = in->sz == 8;

    if (!(tr_mode & MODE_FSGSBASE)) {
        svc(SVC_UD);
    } else if (in->sub < 2) {
        mov_reg(sf, in->rm, base);
    } else if (sf) {
        /* It has to be canonical. */
        sbfx(1, S0, in->rm, 0, 48);
        logic_reg(1, 2, 0, S0, S0, in->rm);
        cbz(0, 1, S0, 2);
        svc(SVC_GP);
        mov_reg(1, base, in->rm);
    } else {
        mov_reg(0, base, in->rm);
    }
}

static void emit_save_restore(const Insn *in)
{
    mov_reg(1, S0, addr_reg(in));
    movimm(S2, in->sz == 8);
    svc(in->op == OP_FXSAVE ? SVC_FXSAVE :
        in->op == OP_FXRSTOR ? SVC_FXRSTOR :
        in->op == OP_XSAVE ? SVC_XSAVE : SVC_XRSTOR);
}

void emit_system(const Insn *in)
{
    switch (in->op) {
    case OP_SYSCALL:
        svc_next(SVC_SYSCALL, in);
        break;
    case OP_SYSRET:
        movimm(S0, in->sz == 8);
        svc(SVC_SYSRET);
        break;
    case OP_SYSENTER:
        svc(SVC_SYSENTER);
        break;
    case OP_SYSEXIT:
        movimm(S0, in->sz == 8);
        svc(SVC_SYSEXIT);
        break;
    case OP_IRET:
        movimm(S0, in->sz);
        svc(SVC_IRET);
        break;
    case OP_INT:
        movimm(S1, in->imm & 0xff);
        svc_next(SVC_INT, in);
        break;
    case OP_INT3:
        svc_next(SVC_INT3, in);
        break;
    case OP_FAR:
        emit_far(in);
        break;
    case OP_HLT:
        svc_next(SVC_HLT, in);
        break;
    case OP_CPUID:
        svc(SVC_CPUID);
        break;
    case OP_RDTSC:
    case OP_RDTSCP:
        emit_rdtsc(in);
        break;
    case OP_RDPID:
        ldst(1, 4, in->rm, CLOCK_FIELD(tsc_aux));
        break;
    case OP_RDMSR:
        svc(SVC_RDMSR);
        break;
    case OP_WRMSR:
        svc_next(SVC_WRMSR, in);
        break;
    case OP_CLI:
        if (tr_user) {
            svc(SVC_CLI);
        } else {
            ldst(1, 8, S0, KERNEL_FIELD(rflags));
            movimm(S1, 0x200);
            logic_sh(1, 0, 1, S0, S0, S1, 0, 0);    /* bic */
            ldst(0, 8, S0, KERNEL_FIELD(rflags));
        }
        break;
    case OP_STI:
        emit_sti(in);
        break;
    case OP_MOV_CR:
        emit_mov_cr(in);
        break;
    case OP_INVLPG:
        mov_reg(1, S0, addr_reg(in));
        svc_next(SVC_INVLPG, in);
        break;
    case OP_INVPCID: {
        int base;

        if (tr_user) {
            svc(SVC_GP);
            break;
        }
        base = addr_reg(in);
        ldst(1, 8, S1, (Addr) { .base = base });
        ldst(1, 8, S2, (Addr) { .base = base, .imm = 8 });
        mov_reg(1, S0, in->reg);
        svc_next(SVC_INVPCID, in);
        break;
    }
    case OP_WBINVD:
        /* Nothing to do, all memory is coherent. */
        if (tr_user) {
            svc(SVC_GP);
        }
        break;
    case OP_CLTS:
        svc(SVC_CLTS);
        break;
    case OP_LGDT:
        emit_table(in);
        break;
    case OP_LTR:
        emit_sysseg(in);
        break;
    case OP_MOV_SEG:
        emit_mov_seg(in);
        break;
    case OP_IN:
    case OP_OUT:
        emit_port(in);
        break;
    case OP_SWAPGS:
        if (tr_user) {
            svc(SVC_GP);
        } else {
            ldst(1, 8, S0, KERNEL_FIELD(kernel_gs_base));
            ldst(0, 8, R_GSBASE, KERNEL_FIELD(kernel_gs_base));
            mov_reg(1, R_GSBASE, S0);
        }
        break;
    case OP_FSGSBASE:
        emit_fsgsbase(in);
        break;
    case OP_FXSAVE:
    case OP_FXRSTOR:
    case OP_XSAVE:
    case OP_XRSTOR:
        emit_save_restore(in);
        break;
    case OP_XSETBV:
        svc_next(SVC_XSETBV, in);
        break;
    case OP_RDRAND:
        svc(SVC_RDRAND);
        gpr_write(in->rm, in->sz, false, S0);
        /* CF is set, and all others are clear. */
        msr_nzcv(XZR);
        movimm(R_PF, 1);
        mov_reg(1, R_AF, R_PF);
        break;
    default:
        /* MOV DR, XGETBV and what else is rare */
        emit_fallback();
        break;
    }
}
