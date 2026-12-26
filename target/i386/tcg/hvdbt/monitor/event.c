/*
 * hvdbt: exceptions, interrupts, and other ways to change the privilege level
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Each of these ends with go_to(): the instruction is done, and what follows
 * is found when the monitor leaves.  An exception that comes up while another
 * is delivered only replaces the address.
 */
#include "monitor.h"
#include "../segments.h"

void go_to(uint64_t rip)
{
    cpu->rip = rip;
    cpu->at_boundary = true;
}

/* Interrupts wait until the instruction at @rip has run. */
void shadow_set(uint64_t rip)
{
    cpu->kernel->shadow_rip = rip;
    cpu->shadow_running = false;
}

/* ---- RFLAGS ---- */

uint64_t rflags_get(void)
{
    uint64_t v, nzcv = cpu->s.spsr;
    uint32_t pf = cpu->s.x[R_PF] & 0xff;

    /* The kernel's page is out of reach for CPL 3, and has IF and IOPL. */
    v = cpu->kernel->rflags;
    if (cpu->s.cpl) {
        v &= FL_IF | FL_IOPL;
        v |= cpu->page->rflags & (FL_NT | FL_AC | FL_ID);
    }
    v &= FL_ALL & ~(FL_ARITH | FL_DF);
    v |= FL_FIXED;
    v |= nzcv >> 31 & 1 ? FL_SF : 0;
    v |= nzcv >> 30 & 1 ? FL_ZF : 0;
    v |= nzcv >> 29 & 1 ? 0 : FL_CF;            /* inverted */
    v |= nzcv >> 28 & 1 ? FL_OF : 0;
    pf ^= pf >> 4;
    v |= 0x9669 >> (pf & 15) & 1 ? FL_PF : 0;
    v |= (cpu->s.x[R_AF] ^ cpu->s.x[R_PF]) & FL_AF;
    v |= cpu->page->df < 0 ? FL_DF : 0;
    return v;
}

void rflags_set(uint64_t v)
{
    uint64_t nzcv = 0;

    nzcv |= v & FL_SF ? 1ULL << 31 : 0;
    nzcv |= v & FL_ZF ? 1ULL << 30 : 0;
    nzcv |= v & FL_CF ? 0 : 1ULL << 29;
    nzcv |= v & FL_OF ? 1ULL << 28 : 0;
    cpu->s.spsr = (cpu->s.spsr & ~(15ULL << 28)) | nzcv;
    cpu->s.x[R_PF] = v & FL_PF ? 0 : 1;
    cpu->s.x[R_AF] = cpu->s.x[R_PF] ^ (v & FL_AF);
    cpu->page->df = v & FL_DF ? -1 : 1;
    cpu->kernel->rflags = (v & FL_ALL & ~(FL_ARITH | FL_DF)) | FL_FIXED;
    cpu->page->rflags = cpu->kernel->rflags;
}

/* ---- Ways out of the VM ---- */

/*
 * Ends the run of this vCPU at the boundary of an x86 instruction.  The host
 * may change all of the state, so there is nothing to come back to: it starts
 * again at monitor_restart().
 */
void leave_vm(uint32_t reason, uint64_t rip, uint64_t detail)
{
    cpu->s.mxcsr = mxcsr_get();
    cpu->s.rip = rip;
    cpu->s.rflags = rflags_get();
    cpu->s.irq_shadow = cpu->kernel->shadow_rip == rip;
    cpu->s.call[0] = reason;
    cpu->s.call[1] = detail;
    for (;;) {
        monitor_call(CALL_EXIT);
        monitor_restart();
    }
}

/* TCG runs the instruction at @rip. */
void fall_back(uint64_t rip, uint64_t detail)
{
    leave_vm(EXIT_FALLBACK, rip, detail);
}

/* Nothing can be relied on any more, so this does as little as it can. */
void bug(uint64_t code)
{
    cpu->s.call[0] = EXIT_ERROR;
    cpu->s.call[1] = code;
    cpu->s.call[2] = cpu->s.esr;
    cpu->s.call[3] = cpu->s.far;
    for (;;) {
        monitor_call(CALL_EXIT);
    }
}

/* ---- Privilege level ---- */

/* For what x87 instructions store */
void selectors_publish(void)
{
    memcpy(cpu->page->sel, cpu->s.sel, sizeof(cpu->s.sel));
}

/* Emitted 32-bit code relies on it.  For x86 these are undefined. */
void registers_truncate(void)
{
    for (int i = 0; i < 8; i++) {
        cpu->s.x[i] = (uint32_t)cpu->s.x[i];
    }
}

/* On the way to CPL 3: nothing of the kernel stays in what is not of x86. */
void scratch_clear(void)
{
    for (int i = 16; i < 31; i++) {
        if (i != R_PF && i != R_AF && i != R_GSBASE && i != R_FSBASE &&
            i != R_RS) {
            cpu->s.x[i] = 0;
        }
    }
    cpu->s.x[R_PF] &= 0xff;
    cpu->s.x[R_AF] &= 0xff;
    scratch_vectors_clear();
}

void set_cpl(uint32_t cpl, bool compat)
{
    if (compat) {
        registers_truncate();
    }
    cpu->s.compat = compat;
    selectors_publish();
    if (cpu->s.cpl != cpl) {
        if (cpl) {
            scratch_clear();
            cpu->page->rflags = cpu->kernel->rflags;
        } else {
            mxcsr_sanitize();
            /* The kernel relies on canonical values here. */
            cpu->s.x[R_FSBASE] = (int64_t)(cpu->s.x[R_FSBASE] << 16) >> 16;
            cpu->s.x[R_GSBASE] = (int64_t)(cpu->s.x[R_GSBASE] << 16) >> 16;
        }
        WRITE_SYSREG(sp_el0, HVDBT_WINDOW);
        cpu->s.x[R_LOOKUP] = HVDBT_WINDOW + WINDOW_LOOKUP;
        cpu->s.cpl = cpl;
        mmu_activate();
    } else {
        map_mode_check(cpu->map);
    }
}

/* ---- Exceptions ---- */

static bool has_error_code(uint32_t vector)
{
    return vector < 32 && (0x27d00 >> vector & 1);
}

/* What an access that guest_read() or guest_write() has refused leads to */
typedef struct Fault {
    uint32_t vector, error;
    uint64_t cr2;
} Fault;

/* False if another vCPU has made it accessible.  @stack: with SS */
static bool access_fault(uint64_t va, uint32_t n, uint32_t access, bool stack,
                         Fault *fault)
{
    for (int i = 0; i < 2; i++) {
        Walk w;

        if (!canonical(va)) {
            *fault = (Fault) { .vector = stack ? EXC_SS : EXC_GP };
            return true;
        }
        w = mmu_walk(va, access, false);
        if (!w.ok) {
            *fault = (Fault) { EXC_PF, w.error, va };
            return true;
        }
        if ((va & 0xfff) + n <= HVDBT_PAGE) {
            break;
        }
        n -= HVDBT_PAGE - (va & 0xfff);
        va = (va | 0xfff) + 1;
    }
    return false;
}

static void raise_fault(const Fault *fault, uint64_t rip)
{
    if (fault->vector == EXC_PF) {
        raise_pf(fault->cr2, fault->error, rip);
    } else {
        raise_error(fault->vector, fault->error, rip);
    }
}

void raise_access(uint64_t va, uint32_t n, uint32_t access, bool stack,
                  uint64_t rip)
{
    Fault fault;

    if (access_fault(va, n, access, stack, &fault)) {
        raise_fault(&fault, rip);
    } else {
        go_to(rip);                     /* Try again. */
    }
}

/* As the SDM has it in the table for double faults */
static bool contributory(uint32_t vector)
{
    return vector == EXC_DE || (vector >= EXC_TS && vector <= EXC_GP);
}

/* What is delivered.  Only an exception leads to a double fault. */
typedef enum Event { EXCEPTION, SOFTWARE_INT, INTERRUPT } Event;

static void pf_begin(uint64_t va)
{
    cpu->s.cr2 = cpu->kernel->cr2 = va;
    mmu_fault_flush(va);
}

/* An exception of the delivery of @first */
static void deliver_nested(Event event, uint32_t first, Fault fault,
                           uint64_t rip)
{
    if (event == EXCEPTION) {
        uint32_t vector = fault.vector;

        if (first == EXC_DF) {
            leave_vm(EXIT_TRIPLE_FAULT, rip, vector);
        }
        if ((first == EXC_PF && (vector == EXC_PF || contributory(vector))) ||
            (contributory(first) && contributory(vector))) {
            if (vector == EXC_PF) {
                pf_begin(fault.cr2);
            }
            fault = (Fault) { .vector = EXC_DF };
        }
    }
    raise_fault(&fault, rip);
}

/*
 * Delivers an event through the IDT.  @rip: the address of the instruction,
 * which faults report.  INT n and INT3 return to @next.
 */
static void deliver(Event event, uint32_t vector, uint32_t error, uint64_t rip,
                    uint64_t next)
{
    uint64_t gate[2], frame[6], code, target, rsp = cpu->s.x[4], rflags, stack;
    /* EXT: not caused by the program */
    uint32_t ext = event != SOFTWARE_INT;
    uint32_t attr, type, ist, sel, cpl, n = 0;
    uint64_t at = cpu->s.idt_base + vector * 16;
    bool with_error = event == EXCEPTION && has_error_code(vector);
    Fault fault;

#define NESTED(v, e) do {                                                   \
        deliver_nested(event, vector, (Fault) { .vector = (v),              \
                                                .error = (e) + ext }, rip); \
        return;                                                             \
    } while (0)
#define NESTED_ACCESS(va, size, access, stack) do {                         \
        if (access_fault(va, size, access, stack, &fault)) {                \
            deliver_nested(event, vector, fault, rip);                      \
        } else {                                                            \
            go_to(rip);                                                     \
        }                                                                   \
        return;                                                             \
    } while (0)

    if (vector * 16 + 15 > cpu->s.idt_limit) {
        NESTED(EXC_GP, vector * 8 + 2);
    }
    if (!guest_read(at, gate, 16, 0)) {
        NESTED_ACCESS(at, 16, 0, false);
    }
    attr = gate[0] >> 32;
    type = attr >> 8 & 31;
    ist = attr & 7;
    sel = gate[0] >> 16 & 0xffff;
    target = (gate[0] & 0xffff) | (gate[0] >> 32 & 0xffff0000) | gate[1] << 32;
    if ((type != 14 && type != 15) ||
        (event == SOFTWARE_INT && (attr >> 13 & 3) < cpu->s.cpl)) {
        NESTED(EXC_GP, vector * 8 + 2);
    }
    if (!(attr & 0x8000)) {
        NESTED(EXC_NP, vector * 8 + 2);
    }
    if (!(sel & ~3u)) {
        NESTED(EXC_GP, 0);
    }
    if (!descriptor_read(sel, &code, rip) || !(code & DESC_S) ||
        !(code & DESC_CODE) || desc_dpl(code) > cpu->s.cpl ||
        !(code & DESC_L) || (code & DESC_D)) {
        NESTED(EXC_GP, sel & ~3u);
    }
    if (!(code & DESC_P)) {
        NESTED(EXC_NP, sel & ~3u);
    }
    cpl = code & DESC_CONFORMING ? cpu->s.cpl : desc_dpl(code);
    if (cpl == 1 || cpl == 2) {
        fall_back(rip, vector);
    }

    stack = rsp;
    if (ist || cpl < cpu->s.cpl) {
        uint32_t offset = ist ? 28 + 8 * ist : 4 + 8 * cpl;

        if (offset + 7 > cpu->s.tss_limit) {
            NESTED(EXC_TS, cpu->s.tr & ~3u);
        }
        if (!guest_read(cpu->s.tss_base + offset, &stack, 8, 0)) {
            NESTED_ACCESS(cpu->s.tss_base + offset, 8, 0, false);
        }
    }
    rflags = rflags_get();
    /* RF is set in the image for faults, and what is hidden behind it. */
    if (with_error ||
        (event == EXCEPTION && (vector == EXC_DE || vector == EXC_UD ||
                                vector == EXC_NM || vector == EXC_MF ||
                                vector == EXC_XM))) {
        rflags |= FL_RF;
    }
    if (with_error) {
        frame[n++] = error;
    }
    frame[n++] = event == SOFTWARE_INT ? next : rip;
    frame[n++] = cpu->s.sel[SEG_CS];
    frame[n++] = rflags;
    frame[n++] = rsp;
    frame[n++] = cpu->s.sel[SEG_SS];
    stack = (stack & ~15ULL) - n * 8;
    if (!guest_write(stack, frame, n * 8, 0)) {
        NESTED_ACCESS(stack, n * 8, PF_W, true);
    }
#undef NESTED
#undef NESTED_ACCESS

    /* An interrupt is done, also if this is an exception it has led to. */
    cpu->s.injecting = 0;
    cpu->s.sel[SEG_CS] = (sel & ~3u) | cpl;
    cpu->s.seg[SEG_CS] = desc_segment(code);
    if (cpl < cpu->s.cpl) {
        cpu->s.sel[SEG_SS] = cpl;
        cpu->s.seg[SEG_SS] = (HvdbtSegment) { 0 };
    }
    cpu->s.x[4] = stack;
    shadow_set(NO_SHADOW);
    rflags &= ~(FL_TF | FL_NT | FL_RF | FL_VM);
    if (type == 14) {
        rflags &= ~FL_IF;
    }
    /* First, as it takes the flags of CPL 3 from its page. */
    rflags_set(rflags);
    set_cpl(cpl, false);
    go_to(target);
}

void raise_error(uint32_t vector, uint32_t error, uint64_t rip)
{
    deliver(EXCEPTION, vector, error, rip, 0);
}

void raise(uint32_t vector, uint64_t rip)
{
    raise_error(vector, 0, rip);
}

void raise_pf(uint64_t va, uint32_t error, uint64_t rip)
{
    pf_begin(va);
    raise_error(EXC_PF, error, rip);
}

/* INT n and INT3 */
void do_int(uint32_t vector, bool int3)
{
    deliver(SOFTWARE_INT, int3 ? EXC_BP : vector & 0xff, 0, rip_here(),
            rip_next());
}

/* ---- Interrupts, and requests of the host ---- */

/* The copy is for STI and POPF. */
void irq_waiting_set(bool waiting)
{
    cpu->irq_waiting = cpu->kernel->irq_waiting = waiting;
}

static void irq_state_set(uint32_t state)
{
    irq_waiting_set(state & IRQ_WAITING);
    cpu->kernel->irq_below_tpr = state & IRQ_BELOW_TPR;
    cpu->stop_wanted |= !!(state & IRQ_STOP);
    if (state & IRQ_MEMORY) {
        /* EL0 can be in the middle of an instruction. */
        mmu_drop_tables();
    }
}

/* Asks the host.  Returns the vector of an interrupt, plus 1, or 0. */
uint32_t irq_poll(bool acknowledge)
{
    cpu->s.call[0] = acknowledge;
    monitor_call(CALL_IRQ);
    irq_state_set(cpu->s.call[1]);
    return cpu->s.call[0] <= 256 ? cpu->s.call[0] : 0;
}

/*
 * At a boundary: acts on what is waiting.  Called again and again until there
 * is nothing left to do before the instruction at cpu->rip.
 */
void events_check(void)
{
    if (cpu->rip != cpu->kernel->shadow_rip) {
        cpu->shadow_running = false;
    }
    /*
     * EL0 can be about to make the next request, and an interrupt does not
     * always come before it.
     */
    if (READ_SYSREG(isr_el1) & ISR_I) {
        irq_poll(false);
    }
    if (!cpu->stop_wanted && cpu->irq_waiting &&
        (cpu->kernel->rflags & FL_IF)) {
        if (cpu->kernel->shadow_rip == cpu->rip) {
            cpu->stepping = cpu->shadow_running = true;
            return;
        }
        cpu->s.injecting = irq_poll(true);
    }
    /* The APIC takes it as delivered, so it must not get lost. */
    while (cpu->s.injecting) {
        deliver(INTERRUPT, cpu->s.injecting - 1, 0, cpu->rip, 0);
    }
    /* Each call of irq_poll() can have got this request. */
    if (cpu->stop_wanted) {
        cpu->stop_wanted = false;
        leave_vm(EXIT_BOUNDARY, cpu->rip, 0);
    }
}

/* ---- System calls ---- */

/* CPL 3 does not get to see data segments of the kernel. */
static void selectors_hide(void)
{
    static const uint8_t segs[] = { SEG_ES, SEG_DS, SEG_FS, SEG_GS };

    for (uint32_t i = 0; i < sizeof(segs); i++) {
        uint32_t seg = segs[i];

        if (cpu->s.seg_bad >> (seg + 16) & 1) {
            cpu->s.sel[seg] = cpu->kernel->sel[seg] = 0;
            cpu->s.seg[seg].flags &= ~(uint32_t)(DESC_P >> 32);
            cpu->s.seg_bad &= ~(0x10101u << seg);
            cpu->s.seg_bad |= hvdbt_segment_bad(seg, 0, 0, 0, 0);
        }
    }
}

/* For SYSCALL and others, which do not look at the descriptors */
static HvdbtSegment flat_segment(uint32_t dpl, uint64_t bits)
{
    bits |= DESC_G | DESC_P | DESC_S | DESC_RW | DESC_A;
    return (HvdbtSegment) { 0, UINT32_MAX, bits >> 32 | dpl << 13 };
}

static void selectors_set(uint32_t cs, uint32_t ss, bool compat)
{
    cpu->s.sel[SEG_CS] = cs;
    cpu->s.sel[SEG_SS] = ss;
    cpu->s.seg[SEG_CS] = flat_segment(cs & 3, DESC_CODE |
                                      (compat ? DESC_D : DESC_L));
    cpu->s.seg[SEG_SS] = flat_segment(ss & 3, DESC_D);
}

void do_syscall(void)
{
    uint64_t rflags = rflags_get(), next;
    uint64_t target = cpu->s.compat ? cpu->s.cstar : cpu->s.lstar;
    uint16_t cs = cpu->s.star >> 32 & 0xfffc;

    if (!(cpu->s.efer & EFER_SCE) ||
        (cpu->s.compat && config->intel)) {
        raise(EXC_UD, rip_here());
        return;
    }
    next = rip_next();
    cpu->s.x[1] = next;
    cpu->s.x[11] = rflags & ~FL_RF;
    selectors_set(cs, cs + 8, false);
    rflags_set(rflags & ~cpu->s.sfmask & ~FL_RF);
    set_cpl(0, false);
    go_to(target);
}

void do_sysret(void)
{
    /* rip_here() takes a while, so it is only used for errors. */
    uint64_t rip = cpu->s.x[1], rflags = cpu->s.x[11];
    bool op64 = cpu->s.x[R_S0] & 1;
    uint16_t base = cpu->s.star >> 48;

    if (!(cpu->s.efer & EFER_SCE)) {
        raise(EXC_UD, rip_here());
        return;
    }
    if (cpu->s.cpl || (op64 && !canonical(rip))) {
        raise_error(EXC_GP, 0, rip_here());
        return;
    }
    if ((!op64 && hvdbt_segments_bad(cpu->s.seg_bad, 3)) || (rflags & FL_TF)) {
        fall_back(rip_here(), rflags);
    }
    selectors_set((base + (op64 ? 16 : 0)) | 3, (base + 8) | 3, !op64);
    rflags_set((rflags & 0x3c7fd7) | FL_FIXED);
    set_cpl(3, !op64);
    go_to(op64 ? rip : (uint32_t)rip);
}

void do_sysenter(void)
{
    uint16_t cs = cpu->s.sysenter_cs & 0xfffc;

    if (!cpu->s.compat && !config->intel) {
        raise(EXC_UD, rip_here());
        return;
    }
    if (!cs) {
        raise_error(EXC_GP, 0, rip_here());
        return;
    }
    rflags_set(rflags_get() & ~(FL_IF | FL_RF | FL_VM));
    selectors_set(cs, cs + 8, false);
    cpu->s.x[4] = cpu->s.sysenter_esp;
    set_cpl(0, false);
    go_to(cpu->s.sysenter_eip);
}

void do_sysexit(void)
{
    uint64_t here = rip_here(), rip = cpu->s.x[2], rsp = cpu->s.x[1];
    bool op64 = cpu->s.x[R_S0] & 1;
    uint16_t cs = cpu->s.sysenter_cs & 0xfffc;

    if (!cpu->s.compat && !config->intel) {
        raise(EXC_UD, here);
        return;
    }
    if (cpu->s.cpl || !cs ||
        (op64 && (!canonical(rip) || !canonical(rsp)))) {
        raise_error(EXC_GP, 0, here);
        return;
    }
    if (!op64 && hvdbt_segments_bad(cpu->s.seg_bad, 3)) {
        fall_back(here, cs);
    }
    cs += op64 ? 32 : 16;
    selectors_set(cs | 3, (cs + 8) | 3, !op64);
    cpu->s.x[4] = op64 ? rsp : (uint32_t)rsp;
    set_cpl(3, !op64);
    go_to(op64 ? rip : (uint32_t)rip);
}

/* ---- IRET and far transfers ---- */

/*
 * Checks SS for a return, and gets what goes into the register with it.  False:
 * this has raised an exception.
 */
static bool stack_segment_check(uint32_t ss, uint32_t cpl, bool compat,
                                uint64_t here, HvdbtSegment *segment)
{
    uint64_t d;

    if (!(ss & ~3u)) {
        /* A null selector is fine for 64-bit code, except at CPL 3. */
        if (!compat && cpl != 3 && (ss & 3) == cpl) {
            *segment = flat_segment(cpl, DESC_D);
            return true;
        }
        raise_error(EXC_GP, 0, here);
        return false;
    }
    if (!descriptor_read(ss, &d, here) || (ss & 3) != cpl ||
        desc_dpl(d) != cpl || !(d & DESC_S) || (d & DESC_CODE) ||
        !(d & DESC_RW)) {
        raise_error(EXC_GP, ss & ~3u, here);
        return false;
    }
    if (!(d & DESC_P)) {
        raise_error(EXC_SS, ss & ~3u, here);
        return false;
    }
    if (compat && !stack_usable(desc_segment(d))) {
        fall_back(here, d);
    }
    *segment = desc_segment(d);
    return true;
}

/* Whether 32-bit code can run here with this CS */
static void compat_check(uint64_t code, uint32_t cpl, uint64_t here)
{
    if (cpl != 3 || !(code & DESC_D) || !desc_flat(code) ||
        hvdbt_segments_bad(cpu->s.seg_bad, cpl)) {
        fall_back(here, code);
    }
}

void do_iret(void)
{
    uint64_t here = rip_here(), rsp = cpu->s.x[4], f[5], code, mask;
    uint32_t access = cpu->s.cpl == 3 ? PF_U : 0, size = cpu->s.x[R_S0];
    uint32_t cs, ss, cpl;
    uint64_t rflags = rflags_get();
    HvdbtSegment stack;
    bool compat;

    /*
     * 16 and 32-bit forms, which are rare, and a nested task, for which there
     * is a #GP.
     */
    if (size != 8 || cpu->s.compat || (rflags & FL_NT)) {
        fall_back(here, size);
    }
    if (!guest_read(rsp, f, sizeof(f), access)) {
        raise_access(rsp, sizeof(f), access, true, here);
        return;
    }
    cs = f[1] & 0xffff;
    ss = f[4] & 0xffff;
    cpl = cs & 3;
    if (!(cs & ~3u)) {
        raise_error(EXC_GP, 0, here);
        return;
    }
    if (!descriptor_read(cs, &code, here) || !(code & DESC_S) ||
        !(code & DESC_CODE) || cpl < cpu->s.cpl ||
        (code & DESC_CONFORMING ? desc_dpl(code) > cpl :
                                  desc_dpl(code) != cpl)) {
        raise_error(EXC_GP, cs & ~3u, here);
        return;
    }
    if (!(code & DESC_P)) {
        raise_error(EXC_NP, cs & ~3u, here);
        return;
    }
    if (cpl == 1 || cpl == 2 || (f[2] & FL_TF)) {
        fall_back(here, f[2]);
    }
    compat = !(code & DESC_L);
    if (compat) {
        compat_check(code, cpl, here);
    }
    if (!stack_segment_check(ss, cpl, compat, here, &stack)) {
        return;
    }
    if (!compat && !canonical(f[0])) {
        raise_error(EXC_GP, 0, here);
        return;
    }
    mask = FL_ARITH | FL_DF | FL_NT | FL_RF | FL_AC | FL_ID;
    if (cpu->s.cpl == 0) {
        mask |= FL_IOPL | FL_IF;
    } else if (cpu->s.cpl <= (rflags >> 12 & 3)) {
        mask |= FL_IF;
    }
    rflags_set((rflags & ~mask) | (f[2] & mask));
    cpu->s.x[4] = compat ? (uint32_t)f[3] : f[3];
    cpu->s.sel[SEG_CS] = cs;
    cpu->s.sel[SEG_SS] = ss;
    cpu->s.seg[SEG_CS] = desc_segment(code);
    cpu->s.seg[SEG_SS] = stack;
    if (cpl && !cpu->s.cpl && cpu->s.seg_bad >> 16) {
        selectors_hide();
    }
    set_cpl(cpl, compat);
    go_to(compat ? (uint32_t)f[0] : f[0]);
}

/*
 * Far RET, CALL and JMP between code segments of CPL 3, which is how a program
 * changes between 64 and 32-bit code.  TCG does all others.
 *
 * x16: offset, x17: selector, x22: 0 RET, 1 CALL, 2 JMP, in bits 8 to 15 the
 * operand size and from bit 16 what RET adds to RSP.
 */
void do_far(void)
{
    uint64_t here = rip_here(), offset = cpu->s.x[R_S0], rsp = cpu->s.x[4];
    uint64_t code, frame[2] = { 0, 0 };
    uint32_t sel = cpu->s.x[R_S1] & 0xffff, arg = cpu->s.x[R_S2];
    uint32_t kind = arg & 3, size = arg >> 8 & 15;
    bool compat;

    if (cpu->s.cpl != 3 || (size != 4 && size != 8)) {
        fall_back(here, arg);
    }
    if (kind == 0) {
        if (!guest_read(rsp, frame, size * 2, PF_U)) {
            raise_access(rsp, size * 2, PF_U, true, here);
            return;
        }
        offset = size == 8 ? frame[0] : (uint32_t)frame[0];
        sel = (size == 8 ? frame[1] : frame[0] >> 32) & 0xffff;
    }
    if (!(sel & ~3u)) {
        raise_error(EXC_GP, 0, here);
        return;
    }
    if (!descriptor_read(sel, &code, here)) {
        raise_error(EXC_GP, sel & ~3u, here);
        return;
    }
    if (!(code & DESC_S)) {
        fall_back(here, code);          /* a gate */
    }
    if (!(code & DESC_CODE) || (kind == 0 && (sel & 3) != 3) ||
        (!(code & DESC_CONFORMING) && desc_dpl(code) != 3)) {
        raise_error(EXC_GP, sel & ~3u, here);
        return;
    }
    if (!(code & DESC_P)) {
        raise_error(EXC_NP, sel & ~3u, here);
        return;
    }
    compat = !(code & DESC_L);
    if (compat) {
        compat_check(code, 3, here);
        if (!stack_usable(cpu->s.seg[SEG_SS])) {
            fall_back(here, cpu->s.seg[SEG_SS].flags);
        }
        offset = (uint32_t)offset;
    } else if (!canonical(offset)) {
        raise_error(EXC_GP, 0, here);
        return;
    }
    if (kind == 1) {
        uint64_t next = rip_next();

        rsp -= size * 2;
        rsp = cpu->s.compat ? (uint32_t)rsp : rsp;
        if (size == 8) {
            frame[0] = next;
            frame[1] = cpu->s.sel[SEG_CS];
        } else {
            frame[0] = (uint32_t)next | (uint64_t)cpu->s.sel[SEG_CS] << 32;
        }
        if (!guest_write(rsp, frame, size * 2, PF_U)) {
            raise_access(rsp, size * 2, PF_U | PF_W, true, here);
            return;
        }
    } else if (kind == 0) {
        rsp += size * 2 + (arg >> 16);
    }
    cpu->s.x[4] = cpu->s.compat || compat ? (uint32_t)rsp : rsp;
    cpu->s.sel[SEG_CS] = sel | 3;
    cpu->s.seg[SEG_CS] = desc_segment(code);
    set_cpl(3, compat);
    go_to(offset);
}
