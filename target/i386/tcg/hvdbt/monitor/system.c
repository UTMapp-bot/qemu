/*
 * hvdbt: instructions of an operating system, and saving of registers
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * All of these check the privilege level here.  The translator does not have
 * to, and EL0 can make any request whenever it wants.  Unless go_to() has been
 * called EL0 goes on after the SVC.
 */
#include "monitor.h"
#include "../segments.h"

#define MSR_APIC_FIRST      0x800
#define MSR_APIC_LAST       0x8ff
#define MSR_SYSENTER_CS     0x174
#define MSR_SYSENTER_ESP    0x175
#define MSR_SYSENTER_EIP    0x176
#define MSR_EFER            0xc0000080
#define MSR_STAR            0xc0000081
#define MSR_LSTAR           0xc0000082
#define MSR_CSTAR           0xc0000083
#define MSR_SFMASK          0xc0000084
#define MSR_FS_BASE         0xc0000100
#define MSR_GS_BASE         0xc0000101
#define MSR_KERNEL_GS_BASE  0xc0000102
#define MSR_TSC_AUX         0xc0000103

/* The backdoor of VMware uses other registers of the vCPU. */
#define VMPORT              0x5658

static void fault_gp(uint32_t error)
{
    raise_error(EXC_GP, error, rip_here());
}

/* ---- Segments ---- */

/*
 * False if there is none.  TCG does the instruction at @rip if the table can
 * not be read.
 */
bool descriptor_read(uint32_t sel, uint64_t *d, uint64_t rip)
{
    uint32_t offset = sel & ~7u;
    uint32_t limit = sel & 4 ? cpu->s.ldt_limit : cpu->s.gdt_limit;
    uint64_t base = sel & 4 ? cpu->s.ldt_base : cpu->s.gdt_base;

    if (offset + 7 > limit) {
        return false;
    }
    if (!guest_read(base + offset, d, 8, 0)) {
        fall_back(rip, base + offset);
    }
    return true;
}

static void seg_load(void)
{
    uint32_t seg = cpu->s.x[R_S0] & 7, pop = cpu->s.x[R_S0] >> 8 & 15;
    uint32_t sel = cpu->s.x[R_S1] & 0xffff, error = sel & ~3u;
    uint32_t cpl = cpu->s.cpl;
    uint64_t here = rip_here(), d = 0;

    if (seg == SEG_CS || seg > SEG_GS) {
        raise(EXC_UD, here);
        return;
    }
    if (seg == SEG_SS) {
        if (!error) {
            if (cpu->s.compat || cpl == 3 || (sel & 3) != cpl) {
                fault_gp(0);
                return;
            }
        } else if (!descriptor_read(sel, &d, here) || (sel & 3) != cpl ||
                   desc_dpl(d) != cpl || !(d & DESC_S) || (d & DESC_CODE) ||
                   !(d & DESC_RW)) {
            fault_gp(error);
            return;
        } else if (!(d & DESC_P)) {
            raise_error(EXC_SS, error, here);
            return;
        }
        if (cpu->s.compat && !stack_usable(desc_segment(d))) {
            fall_back(here, d);
        }
    } else {
        uint32_t bad;

        if (error) {
            bool code, conforming;

            if (!descriptor_read(sel, &d, here)) {
                fault_gp(error);
                return;
            }
            code = d & DESC_CODE;
            conforming = code && (d & DESC_CONFORMING);
            if (!(d & DESC_S) || (code && !(d & DESC_RW)) ||
                (!conforming && (desc_dpl(d) < cpl ||
                                 desc_dpl(d) < (sel & 3)))) {
                fault_gp(error);
                return;
            }
            if (!(d & DESC_P)) {
                raise_error(EXC_NP, error, here);
                return;
            }
        }
        bad = cpu->s.seg_bad & ~(0x10101u << seg);
        bad |= hvdbt_segment_bad(seg, sel, d >> 32, desc_base(d),
                                 desc_limit(d));
        if (cpu->s.compat && hvdbt_segments_bad(bad, cpl)) {
            /* TCG does the load and what follows. */
            fall_back(here, d);
        }
        cpu->s.seg_bad = bad;
    }
    if (error && !(d >> 40 & 1)) {
        /* Mark it as accessed. */
        uint64_t base = sel & 4 ? cpu->s.ldt_base : cpu->s.gdt_base;
        uint8_t type = (d >> 40) | 1;

        if (!guest_write(base + (sel & ~7u) + 5, &type, 1, 0)) {
            raise_access(base + (sel & ~7u) + 5, 1, PF_W, false, here);
            return;
        }
    }
    cpu->s.sel[seg] = cpu->kernel->sel[seg] = sel;
    cpu->s.seg[seg] = error ? desc_segment(d | DESC_A) : (HvdbtSegment) { 0 };
    selectors_publish();
    if (seg >= SEG_FS) {
        cpu->s.x[seg == SEG_FS ? R_FSBASE : R_GSBASE] = desc_base(d);
    }
    if (pop) {
        uint64_t rsp = cpu->s.x[4] + pop;

        cpu->s.x[4] = cpu->s.compat ? (uint32_t)rsp : rsp;
    }
    if (seg == SEG_SS) {
        go_to(rip_next());
        shadow_set(cpu->rip);
    }
}

/* VERR, VERW, LAR and LSL */
static void seg_query(void)
{
    uint32_t sel = cpu->s.x[R_S0] & 0xffff, what = cpu->s.x[R_S1] & 3, type;
    uint64_t d;
    bool ok, code;

    cpu->s.x[R_S0] = 0;
    if (!(sel & ~3u) || !descriptor_read(sel, &d, rip_here())) {
        return;
    }
    type = d >> 40 & 15;
    code = type & 8;
    if (what < 2) {
        ok = (d & DESC_S) && (what ? !code && (type & 2) : !code || (type & 2));
    } else {
        /* In long mode: LDT, TSS and, for LAR, a call gate */
        ok = (d & DESC_S) || type == 2 || type == 9 || type == 11 ||
             (what == 2 && type == 12);
    }
    if (!((d & DESC_S) && code && (type & 4)) &&
        (desc_dpl(d) < cpu->s.cpl || desc_dpl(d) < (sel & 3))) {
        ok = false;
    }
    if (ok) {
        cpu->s.x[R_S0] = 1;
        cpu->s.x[R_S1] = what == 2 ? d >> 32 & 0xf0ff00 : desc_limit(d);
    }
}

/* LTR and LLDT */
static void sysseg_load(void)
{
    uint32_t sel = cpu->s.x[R_S0] & 0xffff, offset = sel & ~7u;
    bool ldt = cpu->s.x[R_S1] & 1;
    uint64_t d[2], here = rip_here(), base;
    uint32_t type;

    if (cpu->s.cpl) {
        fault_gp(0);
        return;
    }
    if (!(sel & ~3u)) {
        if (!ldt) {
            fault_gp(0);
            return;
        }
        cpu->s.ldtr = sel;
        cpu->s.ldt_base = 0;
        cpu->s.ldt_limit = 0;
        return;
    }
    if ((sel & 4) || offset + 15 > cpu->s.gdt_limit ||
        !guest_read(cpu->s.gdt_base + offset, d, 16, 0)) {
        fault_gp(sel & ~3u);
        return;
    }
    type = d[0] >> 40 & 31;
    if (type != (ldt ? 2 : 9)) {
        fault_gp(sel & ~3u);
        return;
    }
    if (!(d[0] & DESC_P)) {
        raise_error(EXC_NP, sel & ~3u, here);
        return;
    }
    base = desc_base(d[0]) | d[1] << 32;
    if (ldt) {
        cpu->s.ldtr = sel;
        cpu->s.ldt_base = base;
        cpu->s.ldt_limit = desc_limit(d[0]);
    } else {
        uint8_t busy = d[0] >> 40 | 2;

        if (!guest_write(cpu->s.gdt_base + offset + 5, &busy, 1, 0)) {
            raise_access(cpu->s.gdt_base + offset + 5, 1, PF_W, false, here);
            return;
        }
        cpu->s.tr = sel;
        cpu->s.tss_base = base;
        cpu->s.tss_limit = desc_limit(d[0]);
    }
}

static void table_load(void)
{
    uint64_t base = cpu->s.x[R_S0];
    uint32_t limit = cpu->s.x[R_S1] & 0xffff;

    if (cpu->s.cpl || !canonical(base)) {
        fault_gp(0);
    } else if (cpu->s.x[R_S2] & 1) {
        cpu->s.idt_base = base;
        cpu->s.idt_limit = limit;
    } else {
        cpu->s.gdt_base = base;
        cpu->s.gdt_limit = limit;
    }
}

/* ---- Control registers and MSRs ---- */

void kernel_page_update(void)
{
    cpu->kernel->cr0 = cpu->s.cr0;
    cpu->kernel->cr2 = cpu->s.cr2;
    cpu->kernel->cr3 = cpu->s.cr3;
    cpu->kernel->cr4 = cpu->s.cr4;
    memcpy(cpu->kernel->sel, cpu->s.sel, sizeof(cpu->s.sel));
}

/*
 * With CR0.TS or CR0.EM, and while TCG has to do what depends on MXCSR, EL0 can
 * not use vector registers.
 */
void fpu_trap_update(void)
{
    bool trap = (cpu->s.cr0 & (CR0_TS | CR0_EM)) ||
                !hvdbt_mxcsr_supported(config->host_afp, cpu->page->mxcsr);

    WRITE_SYSREG(cpacr_el1, trap ? 1 << 20 : 3 << 20);
    isb();
}

static void cr_write(void)
{
    uint64_t v = cpu->s.x[R_S1], changed;

    if (cpu->s.cpl) {
        fault_gp(0);
        return;
    }
    switch (cpu->s.x[R_S0]) {
    case 0:
        changed = v ^ cpu->s.cr0;
        if ((changed & (~0xffffffffULL | CR0_PE | CR0_PG)) ||
            (v & 3u << 29) == 1u << 29) {
            fall_back(rip_here(), v);
        }
        cpu->s.cr0 = v | 1 << 4;
        fpu_trap_update();
        if (changed & CR0_WP) {
            mmu_flush_all();
            mmu_activate();
        }
        break;
    case 2:
        cpu->s.cr2 = v;
        break;
    case 3:
        if (v & ~(config->phys_mask | 0xfff |
                  (cpu->s.cr4 & CR4_PCIDE ? CR3_NOFLUSH : 0))) {
            fault_gp(0);
            return;
        }
        go_to(rip_next());
        mmu_write_cr3(v);
        break;
    case 4:
        changed = v ^ cpu->s.cr4;
        if ((v & ~ENGINE_CR4) || !(v & CR4_PAE) ||
            ((changed & v & CR4_PCIDE) && (cpu->s.cr3 & 0xfff))) {
            fall_back(rip_here(), v);
        }
        cpu->s.cr4 = v;
        go_to(rip_next());
        if (changed & (CR4_PGE | CR4_PSE | CR4_PCIDE | CR4_SMEP)) {
            mmu_flush_all();
            mmu_activate();
        }
        code_config_check();
        break;
    case 8:
        if (v & ~15ULL) {
            fault_gp(0);
            return;
        }
        changed = v < cpu->s.tpr;
        cpu->s.tpr = v;
        if (changed && cpu->irq_below_tpr) {
            irq_waiting_set(true);
            go_to(rip_next());
        }
        break;
    default:
        raise(EXC_UD, rip_here());
        return;
    }
    kernel_page_update();
}

static void cr_read(void)
{
    if (cpu->s.cpl) {
        fault_gp(0);
    } else {
        cpu->s.x[R_S0] = cpu->s.tpr;
    }
}

static uint64_t *msr_find(uint32_t msr)
{
    switch (msr) {
    case MSR_SYSENTER_CS:
        return &cpu->s.sysenter_cs;
    case MSR_SYSENTER_ESP:
        return &cpu->s.sysenter_esp;
    case MSR_SYSENTER_EIP:
        return &cpu->s.sysenter_eip;
    case MSR_EFER:
        return &cpu->s.efer;
    case MSR_STAR:
        return &cpu->s.star;
    case MSR_LSTAR:
        return &cpu->s.lstar;
    case MSR_CSTAR:
        return &cpu->s.cstar;
    case MSR_SFMASK:
        return &cpu->s.sfmask;
    case MSR_FS_BASE:
        return &cpu->s.x[R_FSBASE];
    case MSR_GS_BASE:
        return &cpu->s.x[R_GSBASE];
    case MSR_KERNEL_GS_BASE:
        return &cpu->kernel->kernel_gs_base;
    case MSR_TSC_AUX:
        return &cpu->clock->tsc_aux;
    default:
        return NULL;
    }
}

static void msr_read(void)
{
    uint32_t msr = cpu->s.x[1];
    uint64_t *p = msr_find(msr), v;

    if (cpu->s.cpl) {
        fault_gp(0);
        return;
    }
    if (p) {
        v = *p;
    } else if (msr >= MSR_APIC_FIRST && msr <= MSR_APIC_LAST) {
        cpu->s.call[0] = msr;
        monitor_call(CALL_APIC_READ);
        if (!cpu->s.call[1]) {
            fault_gp(0);
            return;
        }
        v = cpu->s.call[0];
    } else {
        fall_back(rip_here(), msr);
    }
    cpu->s.x[0] = (uint32_t)v;
    cpu->s.x[2] = v >> 32;
}

static void msr_write(void)
{
    uint32_t msr = cpu->s.x[1];
    uint64_t *p = msr_find(msr);
    uint64_t v = (uint32_t)cpu->s.x[0] | cpu->s.x[2] << 32, changed;

    if (cpu->s.cpl) {
        fault_gp(0);
        return;
    }
    switch (msr) {
    case MSR_EFER:
        changed = v ^ cpu->s.efer;
        if (changed & ~(uint64_t)(EFER_SCE | EFER_NXE)) {
            fall_back(rip_here(), msr);
        }
        cpu->s.efer = v;
        if (changed & EFER_NXE) {
            mmu_flush_all();
            mmu_activate();
        }
        return;
    case MSR_SYSENTER_ESP:
    case MSR_SYSENTER_EIP:
    case MSR_LSTAR:
    case MSR_CSTAR:
    case MSR_FS_BASE:
    case MSR_GS_BASE:
    case MSR_KERNEL_GS_BASE:
        if (!canonical(v)) {
            fault_gp(0);
            return;
        }
        break;
    case MSR_SFMASK:
        v = (uint32_t)v;
        break;
    case MSR_TSC_AUX:
        if (v >> 32) {
            fault_gp(0);
            return;
        }
        break;
    default:
        break;
    }
    if (p) {
        *p = v;
    } else if (msr >= MSR_APIC_FIRST && msr <= MSR_APIC_LAST) {
        cpu->s.call[0] = msr;
        cpu->s.call[1] = v;
        monitor_call(CALL_APIC_WRITE);
        cpu->irq_below_tpr = true;      /* maybe */
        if (!cpu->s.call[0]) {
            fault_gp(0);
        }
    } else {
        fall_back(rip_here(), msr);
    }
}

static void invpcid(void)
{
    uint64_t type = cpu->s.x[R_S0], pcid = cpu->s.x[R_S1];
    uint64_t va = cpu->s.x[R_S2];

    if (cpu->s.cpl || type > 3 ||
        (type < 2 && ((pcid & ~0xfffULL) ||
                      (pcid && !(cpu->s.cr4 & CR4_PCIDE)))) ||
        (type == 0 && !canonical(va))) {
        fault_gp(0);
        return;
    }
    go_to(rip_next());
    switch (type) {
    case 0:
        mmu_flush_page_of(pcid, va);
        break;
    case 1:
        mmu_flush_pcid(pcid);
        break;
    case 2:
        mmu_flush_all();
        break;
    case 3:
        mmu_flush_nonglobal();
        break;
    }
    mmu_activate();
}

static void xsetbv(void)
{
    uint64_t v = (uint32_t)cpu->s.x[0] | cpu->s.x[2] << 32;

    if (!(cpu->s.cr4 & CR4_OSXSAVE)) {
        raise(EXC_UD, rip_here());
        return;
    }
    if (cpu->s.cpl || (uint32_t)cpu->s.x[1] || !(v & 1) || (v & 6) == 4) {
        fault_gp(0);
        return;
    }
    if (v & ~ENGINE_XCR0) {
        fall_back(rip_here(), v);
    }
    cpu->s.xcr0 = v;
    go_to(rip_next());
    code_config_check();
}

/* ---- RFLAGS and ports ---- */

static bool may_do_io(void)
{
    return cpu->s.cpl <= (cpu->kernel->rflags >> 12 & 3);
}

static void set_if(bool on)
{
    uint64_t rflags = cpu->kernel->rflags;

    if (!may_do_io()) {
        fault_gp(0);
        return;
    }
    if (on && !(rflags & FL_IF)) {
        cpu->kernel->rflags = rflags | FL_IF;
        go_to(rip_next());
        shadow_set(cpu->rip);
    } else if (!on) {
        cpu->kernel->rflags = rflags & ~FL_IF;
    } else {
        go_to(rip_next());
    }
    if (cpu->s.cpl) {
        cpu->page->rflags = cpu->kernel->rflags;
    }
}

static void popf(void)
{
    uint64_t v = cpu->s.x[R_S0], rflags = rflags_get();
    uint64_t mask = FL_ARITH | FL_DF | FL_TF | FL_NT | FL_AC | FL_ID;

    if (cpu->s.cpl == 0) {
        mask |= FL_IOPL | FL_IF;
    } else if (may_do_io()) {
        mask |= FL_IF;
    }
    if (cpu->s.x[R_S2] == 2) {
        mask &= 0xffff;
    }
    v = (rflags & ~(mask | FL_RF)) | (v & mask);
    if (v & FL_TF) {
        fall_back(rip_here(), v);
    }
    rflags_set(v);
    cpu->s.x[4] = cpu->s.compat ? (uint32_t)cpu->s.x[R_S1] : cpu->s.x[R_S1];
    go_to(rip_next());
}

/* The bitmap in the TSS, for what IOPL does not allow */
static bool port_allowed(uint32_t port, uint32_t size)
{
    uint16_t at, bits;

    if (may_do_io()) {
        return true;
    }
    if (cpu->s.tss_limit < 103) {
        return false;
    }
    if (!guest_read(cpu->s.tss_base + 102, &at, 2, 0)) {
        fall_back(rip_here(), cpu->s.tss_base);
    }
    if (at + port / 8 + 1 > cpu->s.tss_limit) {
        return false;
    }
    if (!guest_read(cpu->s.tss_base + at + port / 8, &bits, 2, 0)) {
        fall_back(rip_here(), cpu->s.tss_base + at);
    }
    return !(bits >> port % 8 & ((1 << size) - 1));
}

static void port_io(bool out)
{
    uint32_t port = cpu->s.x[R_S0] & 0xffff, size = cpu->s.x[R_S1];

    if (size != 1 && size != 2 && size != 4) {
        fault_gp(0);
        return;
    }
    if (!port_allowed(port, size)) {
        fault_gp(0);
        return;
    }
    if (port == VMPORT) {
        fall_back(rip_here(), port);
    }
    cpu->s.call[0] = port;
    cpu->s.call[1] = size;
    cpu->s.call[2] = out;
    cpu->s.call[3] = out ? (uint32_t)cpu->s.x[R_S2] : 0;
    monitor_call(CALL_PORT);
    cpu->irq_below_tpr = true;          /* maybe, as after CALL_MMIO */
    if (!out) {
        cpu->s.x[R_S0] = cpu->s.call[0];
    }
}

static void cpuid(void)
{
    cpu->s.call[0] = (uint32_t)cpu->s.x[0];
    cpu->s.call[1] = (uint32_t)cpu->s.x[1];
    cpu->s.call[2] = cpu->s.cr4;
    cpu->s.call[3] = cpu->s.xcr0;
    monitor_call(CALL_CPUID);
    cpu->s.x[0] = (uint32_t)cpu->s.call[0];
    cpu->s.x[3] = (uint32_t)cpu->s.call[1];
    cpu->s.x[1] = (uint32_t)cpu->s.call[2];
    cpu->s.x[2] = (uint32_t)cpu->s.call[3];
}

static void hlt(void)
{
    uint64_t next;

    if (cpu->s.cpl) {
        fault_gp(0);
        return;
    }
    if (!(cpu->kernel->rflags & FL_IF)) {
        fall_back(rip_here(), 0);
    }
    /*
     * If QEMU wants the vCPU it sees one that is halted, or one that has got
     * its interrupt.  The code cache can be empty after the call.
     */
    next = rip_next();
    go_to(rip_here());
    if (cpu->irq_waiting) {
        irq_poll(false);
    }
    while (!cpu->irq_waiting && !cpu->stop_wanted) {
        monitor_call(CALL_HALT);
        if (cpu->s.code_reset) {
            code_reset();
        }
        irq_poll(false);
    }
    go_to(next);
    /* What wakes it up then can be an NMI, which returns there, too. */
    cpu->s.halted = !cpu->irq_waiting;
}

/*
 * ---- MXCSR ----
 *
 * FPCR is s3_3_c4_c4_0 and FPSR s3_3_c4_c4_1, for a compiler which is told not
 * to use vector registers.
 */

#define FPCR_FIZ    (1 << 0)
#define FPCR_AH     (1 << 1)
#define FPCR_NEP    (1 << 2)
#define FPCR_IOE    (1 << 8)
#define FPCR_DZE    (1 << 9)
#define FPCR_OFE    (1 << 10)
#define FPCR_UFE    (1 << 11)
#define FPCR_IXE    (1 << 12)
#define FPCR_IDE    (1 << 15)
#define FPCR_FZ     (1 << 24)

static uint64_t fpcr_of(uint32_t mxcsr)
{
    static const uint8_t rounding[4] = { 0, 2, 1, 3 };
    bool daz = mxcsr & MXCSR_DAZ, ftz = mxcsr & MXCSR_FTZ;
    uint64_t v = (uint64_t)rounding[mxcsr >> 13 & 3] << 22;

    /* An exception which is not masked traps, and becomes a #XM. */
    v |= mxcsr & 0x80 ? 0 : FPCR_IOE;
    v |= mxcsr & 0x100 ? 0 : FPCR_IDE;
    v |= mxcsr & 0x200 ? 0 : FPCR_DZE;
    v |= mxcsr & 0x400 ? 0 : FPCR_OFE;
    v |= mxcsr & 0x800 ? 0 : FPCR_UFE;
    v |= mxcsr & 0x1000 ? 0 : FPCR_IXE;
    if (config->host_afp) {
        /*
         * AH and NEP: results for NaN, zeros and denormals, and what is above
         * a scalar, as on x86.
         */
        v |= FPCR_AH | FPCR_NEP | (daz ? FPCR_FIZ : 0) | (ftz ? FPCR_FZ : 0);
    } else {
        /*
         * The NaN of an invalid operation has the other sign on x86, and FZ is
         * for operands, too.  Where that makes a difference the instruction
         * traps, and TCG does it: see fp_exception().
         */
        v |= FPCR_IOE | (ftz ? FPCR_FZ : 0) | (ftz && !daz ? FPCR_IDE : 0);
    }
    return v;
}

/* Exception flags of FPSR or ESR_EL1, as those of MXCSR */
static uint32_t mxcsr_flags(uint64_t v)
{
    return (v & 1) | (v >> 7 & 1) << 1 | (v >> 1 & 15) << 2;
}

/* A trapped operation.  FPSR does not have its flags. */
void fp_exception(void)
{
    uint32_t flags = mxcsr_flags(cpu->s.esr), mxcsr = mxcsr_get();

    if (insn_kind() == INSN_QUIET) {
        /* The flags are not those of the x86 instruction: see emit_recip(). */
        WRITE_SYSREG(s3_3_c4_c4_1, cpu->s.x[R_S0]);
        fall_back(rip_here(), cpu->s.esr);
    }
    if (!(flags & ~(mxcsr >> 7))) {
        /* It is masked. */
        fall_back(rip_here(), cpu->s.esr);
    }
    mxcsr_set(mxcsr | flags);
    raise(cpu->s.cr4 & CR4_OSXMMEXCPT ? EXC_XM : EXC_UD, rip_here());
}

/*
 * CpuPage has the control bits, and without FEAT_AFP the denormal flag.  Then
 * FPSR.IDC, which is set with FPCR.FZ, is for flushed operands.  x86 has no flag
 * for these.
 */
void mxcsr_set(uint32_t v)
{
    uint32_t in_page = 0xffc0 | (config->host_afp ? 0 : MXCSR_DE);
    uint64_t fpsr = 0;

    fpsr |= v & 1 ? 1 : 0;                          /* invalid */
    fpsr |= v & 2 ? 1 << 7 : 0;                     /* denormal */
    fpsr |= v & 4 ? 1 << 1 : 0;                     /* divide by zero */
    fpsr |= v & 8 ? 1 << 2 : 0;                     /* overflow */
    fpsr |= v & 16 ? 1 << 3 : 0;                    /* underflow */
    fpsr |= v & 32 ? 1 << 4 : 0;                    /* inexact */
    WRITE_SYSREG(s3_3_c4_c4_0, fpcr_of(v));
    WRITE_SYSREG(s3_3_c4_c4_1, fpsr);
    cpu->page->mxcsr = v & in_page;
    fpu_trap_update();
}

uint32_t mxcsr_get(void)
{
    uint32_t control = cpu->page->mxcsr & 0xffff;
    uint32_t flags = mxcsr_flags(READ_SYSREG(s3_3_c4_c4_1));

    if (!config->host_afp) {
        flags &= ~MXCSR_DE;
        if ((control & MXCSR_FTZ) && (flags & 16)) {
            flags |= 32;                /* A flushed result is not exact. */
        }
    }
    return control | flags;
}

/* EL0 can have set FPCR to what no MXCSR gives. */
void mxcsr_sanitize(void)
{
    uint64_t want = fpcr_of(cpu->page->mxcsr);

    if (READ_SYSREG(s3_3_c4_c4_0) != want) {
        WRITE_SYSREG(s3_3_c4_c4_0, want);
    }
}

/* ---- FXSAVE, XSAVE ---- */

typedef struct FxImage {
    uint16_t fcw, fsw;
    uint8_t tags, zero;
    uint16_t fop;
    uint32_t fip, fcs, fdp, fds;
    uint32_t mxcsr, mxcsr_mask;
    uint64_t st[8][2];
    uint64_t xmm[16][2];
} __attribute__((aligned(16))) FxImage;

#define FX_X87_SIZE     160
#define FSW_ES          0x8080      /* ES and B */
#define XSTATE_X87      1
#define XSTATE_SSE      2
#define XSTATE_AVX      4

static void image_from_x87(FxImage *fx, bool wide)
{
    const CpuPage *p = cpu->page;
    uint32_t top = p->fp_top & 7;

    fx->fcw = p->fcw;
    fx->fsw = (p->fsw & ~0x3800) | top << 11;
    fx->tags = p->fp_tags;
    fx->zero = 0;
    fx->fop = p->fop & 0x7ff;
    fx->fip = p->fip;
    fx->fdp = p->fdp;
    fx->fcs = wide ? p->fip >> 32 : p->fcs;
    fx->fds = wide ? p->fdp >> 32 : p->fds;
    for (int i = 0; i < 8; i++) {
        fx->st[i][0] = p->mm[(top + i) & 7];
        fx->st[i][1] = p->fp_exp[(top + i) & 7];
    }
}

static void x87_from_image(const FxImage *fx, bool wide)
{
    CpuPage *p = cpu->page;
    uint32_t top = fx->fsw >> 11 & 7;

    p->fcw = (fx->fcw & 0x1f3f) | 0x40;
    p->fsw = fx->fsw & ~(0x3800 | FSW_ES);
    if (p->fsw & ~p->fcw & 0x3f) {
        p->fsw |= FSW_ES;
    }
    p->fp_top = top;
    p->fp_tags = fx->tags;
    p->fop = fx->fop & 0x7ff;
    p->fip = fx->fip | (wide ? (uint64_t)fx->fcs << 32 : 0);
    p->fdp = fx->fdp | (wide ? (uint64_t)fx->fds << 32 : 0);
    if (!wide) {
        p->fcs = fx->fcs;
        p->fds = fx->fds;
    }
    for (int i = 0; i < 8; i++) {
        p->mm[(top + i) & 7] = fx->st[i][0];
        p->fp_exp[(top + i) & 7] = fx->st[i][1];
    }
}

/* True if the instruction can go on */
static bool fpu_usable(uint32_t align)
{
    if (cpu->s.cr0 & (CR0_TS | CR0_EM)) {
        raise(EXC_NM, rip_here());
        return false;
    }
    if (!canonical(cpu->s.x[R_S0]) || (cpu->s.x[R_S0] & (align - 1))) {
        raise_error(EXC_GP, 0, rip_here());
        return false;
    }
    if (!(cpu->s.cr4 & 1 << 9) || (cpu->s.efer & 1 << 14)) {
        /* Without OSFXSR, or with FFXSR, parts are left out. */
        fall_back(rip_here(), 0);
    }
    return true;
}

static bool area_read(uint32_t offset, void *to, uint32_t n)
{
    uint64_t va = cpu->s.x[R_S0] + offset;
    uint32_t access = cpu->s.cpl == 3 ? PF_U : 0;

    if (guest_read(va, to, n, access)) {
        return true;
    }
    raise_access(va, n, access, insn_uses_stack(false), rip_here());
    return false;
}

static bool area_write(uint32_t offset, const void *from, uint32_t n)
{
    uint64_t va = cpu->s.x[R_S0] + offset;
    uint32_t access = cpu->s.cpl == 3 ? PF_U : 0;

    if (guest_write(va, from, n, access)) {
        return true;
    }
    raise_access(va, n, access | PF_W, insn_uses_stack(true), rip_here());
    return false;
}

static void fxsave(void)
{
    uint32_t xmms = cpu->s.compat ? 8 : 16;
    uint64_t v[24][2];
    FxImage fx;

    if (!fpu_usable(16)) {
        return;
    }
    image_from_x87(&fx, cpu->s.x[R_S2]);
    fx.mxcsr = mxcsr_get();
    fx.mxcsr_mask = 0xffff;
    vectors_get(v);
    memcpy(fx.xmm, v, xmms * 16);
    area_write(0, &fx, FX_X87_SIZE + xmms * 16);
}

static void fxrstor(void)
{
    uint32_t xmms = cpu->s.compat ? 8 : 16;
    uint64_t v[24][2];
    FxImage fx;

    if (!fpu_usable(16) || !area_read(0, &fx, FX_X87_SIZE + xmms * 16)) {
        return;
    }
    if (fx.mxcsr & ~0xffffu) {
        fault_gp(0);
        return;
    }
    x87_from_image(&fx, cpu->s.x[R_S2]);
    vectors_get(v);
    memcpy(v, fx.xmm, xmms * 16);
    vectors_set(v);
    mxcsr_set(fx.mxcsr);
}

static bool xsave_usable(uint64_t *features)
{
    if (!(cpu->s.cr4 & CR4_OSXSAVE)) {
        raise(EXC_UD, rip_here());
        return false;
    }
    *features = ((uint32_t)cpu->s.x[0] | cpu->s.x[2] << 32) & cpu->s.xcr0;
    return fpu_usable(64);
}

static void xsave(void)
{
    uint32_t xmms = cpu->s.compat ? 8 : 16;
    uint64_t v[24][2], features, header[8];
    FxImage fx;

    if (!xsave_usable(&features) || !area_read(512, header, 8)) {
        return;
    }
    vectors_get(v);
    if (features & XSTATE_X87) {
        image_from_x87(&fx, cpu->s.x[R_S2]);
        if (!area_write(0, &fx, 24) || !area_write(32, fx.st, 128)) {
            return;
        }
    }
    if (features & (XSTATE_SSE | XSTATE_AVX)) {
        fx.mxcsr = mxcsr_get();
        fx.mxcsr_mask = 0xffff;
        if (!area_write(24, &fx.mxcsr, 8)) {
            return;
        }
    }
    if ((features & XSTATE_SSE) && !area_write(FX_X87_SIZE, v, xmms * 16)) {
        return;
    }
    if (features & XSTATE_AVX) {
        uint64_t high[16][2];

        memcpy(high, v[16], 8 * 16);
        memcpy(high + 8, cpu->page->ymm_hi + 8, 8 * 16);
        if (!area_write(576, high, xmms * 16)) {
            return;
        }
    }
    /* What is not asked for keeps its bit. */
    header[0] |= features;
    area_write(512, header, 8);
}

static void xrstor(void)
{
    uint32_t xmms = cpu->s.compat ? 8 : 16;
    uint64_t v[24][2], features, header[8], high[16][2] = { };
    FxImage fx = { .fcw = 0x37f };
    uint32_t mxcsr = 0;

    if (!xsave_usable(&features) || !area_read(512, header, 64)) {
        return;
    }
    if ((header[0] & ~cpu->s.xcr0) || header[1] || header[2]) {
        /* The compact format, or a #GP */
        fall_back(rip_here(), header[0]);
    }
    if (features & header[0] & XSTATE_X87) {
        if (!area_read(0, &fx, FX_X87_SIZE)) {
            return;
        }
    }
    if (features & (XSTATE_SSE | XSTATE_AVX)) {
        if (!area_read(24, &mxcsr, 4)) {
            return;
        }
        if (mxcsr & ~0xffffu) {
            fault_gp(0);
            return;
        }
    }
    memset(fx.xmm, 0, sizeof(fx.xmm));
    if ((features & header[0] & XSTATE_SSE) &&
        !area_read(FX_X87_SIZE, fx.xmm, xmms * 16)) {
        return;
    }
    if ((features & header[0] & XSTATE_AVX) &&
        !area_read(576, high, xmms * 16)) {
        return;
    }

    vectors_get(v);
    if (features & XSTATE_X87) {
        x87_from_image(&fx, cpu->s.x[R_S2]);
    }
    if (features & XSTATE_SSE) {
        memcpy(v, fx.xmm, xmms * 16);
    }
    if (features & XSTATE_AVX) {
        memcpy(v[16], high, 8 * 16);
        if (!cpu->s.compat) {
            memcpy(cpu->page->ymm_hi + 8, high + 8, 8 * 16);
        }
    }
    vectors_set(v);
    if (features & (XSTATE_SSE | XSTATE_AVX)) {
        mxcsr_set(mxcsr);
    }
}

/* ---- All requests ---- */

void system_request(uint32_t number)
{
    switch (number) {
    case SVC_FALLBACK:
        fall_back(rip_here(), 0);
    case SVC_UD:
        raise(EXC_UD, rip_here());
        break;
    case SVC_GP:
        fault_gp(0);
        break;
    case SVC_DE:
        raise(EXC_DE, rip_here());
        break;
    case SVC_HLT:
        hlt();
        break;
    case SVC_CPUID:
        cpuid();
        break;
    case SVC_RDMSR:
        msr_read();
        break;
    case SVC_WRMSR:
        msr_write();
        break;
    case SVC_CLI:
        set_if(false);
        break;
    case SVC_STI:
        set_if(true);
        break;
    case SVC_POPF:
        popf();
        break;
    case SVC_CR_READ:
        cr_read();
        break;
    case SVC_CR_WRITE:
        cr_write();
        break;
    case SVC_CLTS:
        if (cpu->s.cpl) {
            fault_gp(0);
            break;
        }
        cpu->s.cr0 &= ~(uint64_t)CR0_TS;
        fpu_trap_update();
        kernel_page_update();
        break;
    case SVC_INVLPG:
        if (cpu->s.cpl) {
            fault_gp(0);
            break;
        }
        mmu_flush_page(cpu->s.x[R_S0]);
        go_to(rip_next());
        break;
    case SVC_INVPCID:
        invpcid();
        break;
    case SVC_TABLE_LOAD:
        table_load();
        break;
    case SVC_TABLE_READ:
        cpu->s.x[R_S0] = cpu->s.x[R_S2] & 1 ? cpu->s.idt_base :
                                              cpu->s.gdt_base;
        cpu->s.x[R_S1] = cpu->s.x[R_S2] & 1 ? cpu->s.idt_limit :
                                              cpu->s.gdt_limit;
        break;
    case SVC_SYSSEG_LOAD:
        sysseg_load();
        break;
    case SVC_SYSSEG_READ:
        cpu->s.x[R_S0] = cpu->s.x[R_S1] & 1 ? cpu->s.ldtr : cpu->s.tr;
        break;
    case SVC_SEG_LOAD:
        seg_load();
        break;
    case SVC_SEG_READ:
        cpu->s.x[R_S0] = cpu->s.sel[(cpu->s.x[R_S0] & 7) % 6];
        break;
    case SVC_SEG_QUERY:
        seg_query();
        break;
    case SVC_IN:
        port_io(false);
        break;
    case SVC_OUT:
        port_io(true);
        break;
    case SVC_LDMXCSR:
        if (cpu->s.x[R_S0] & ~0xffffULL) {
            fault_gp(0);
            break;
        }
        mxcsr_set(cpu->s.x[R_S0]);
        break;
    case SVC_FXSAVE:
        fxsave();
        break;
    case SVC_FXRSTOR:
        fxrstor();
        break;
    case SVC_XSAVE:
        xsave();
        break;
    case SVC_XRSTOR:
        xrstor();
        break;
    case SVC_XSETBV:
        xsetbv();
        break;
    case SVC_RDRAND:
        monitor_call(CALL_RANDOM);
        cpu->s.x[R_S0] = cpu->s.call[0];
        break;
    default:
        raise(EXC_UD, rip_here());
        break;
    }
}
