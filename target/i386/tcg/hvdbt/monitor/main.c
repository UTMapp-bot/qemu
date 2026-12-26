/*
 * hvdbt: entry of the monitor and way back to EL0
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "monitor.h"

#define SPSR_SS     (1ULL << 21)
#define SPSR_NZCV   (15ULL << 28)

#define MAX_STEPS   (1 << 18)

/* Exception classes of ESR_EL1 */
#define EC_UNKNOWN      0x00
#define EC_FP           0x07
#define EC_SVC          0x15
#define EC_SYSREG       0x18
#define EC_INSN_ABORT   0x20
#define EC_PC_ALIGN     0x22
#define EC_DATA_ABORT   0x24
#define EC_FP_EXC       0x2c
#define EC_STEP         0x32

/* These have an address, as an offset from the page, behind them. */
#define SVC_WITH_NEXT \
    (1ULL << SVC_LINK | 1ULL << SVC_SYSCALL | 1ULL << SVC_INT | \
     1ULL << SVC_INT3 | 1ULL << SVC_FAR | 1ULL << SVC_CR_WRITE | \
     1ULL << SVC_POPF | 1ULL << SVC_SEG_LOAD | 1ULL << SVC_STI | \
     1ULL << SVC_INVLPG | 1ULL << SVC_INVPCID | 1ULL << SVC_XSETBV | \
     1ULL << SVC_HLT | 1ULL << SVC_WRMSR)

void monitor_sync(void);
void monitor_irq(void);
void monitor_unexpected(void);
void monitor_start(void);
void bzero(void *d, unsigned long n);

/* ---- For the compiler ---- */

void *memset(void *d, int v, unsigned long n)
{
    uint8_t *p = d;
    uint64_t x = (uint8_t)v * 0x0101010101010101ULL;

    if (!v && n >= 256) {
        for (; (uint64_t)p & 63; n--) {
            *p++ = 0;
        }
        for (; n >= 64; n -= 64, p += 64) {
            asm volatile("dc zva, %0" :: "r" (p) : "memory");
        }
    }
    for (; n >= 8; n -= 8, p += 8) {
        __builtin_memcpy(p, &x, 8);
    }
    while (n--) {
        *p++ = v;
        asm volatile("");
    }
    return d;
}

void *memcpy(void *d, const void *s, unsigned long n)
{
    uint8_t *p = d;
    const uint8_t *q = s;

    for (; n >= 16; n -= 16, p += 16, q += 16) {
        uint64_t a, b;

        __builtin_memcpy(&a, q, 8);
        __builtin_memcpy(&b, q + 8, 8);
        __builtin_memcpy(p, &a, 8);
        __builtin_memcpy(p + 8, &b, 8);
    }
    while (n--) {
        *p++ = *q++;
        asm volatile("");
    }
    return d;
}

void bzero(void *d, unsigned long n)
{
    memset(d, 0, n);
}

void clear_page(void *p)
{
    memset(p, 0, HVDBT_PAGE);
}

/* ---- Leaving ---- */

/*
 * With MDSCR_EL1.SS set EL0 executes one instruction if SPSR.SS is set, too,
 * and none if not.  A step clears SPSR.SS.
 */
static void step_update(void)
{
    if (cpu->stepping) {
        cpu->s.spsr |= SPSR_SS;
    } else {
        cpu->s.spsr &= ~SPSR_SS;
        cpu->shadow_running = false;
    }
    if (cpu->stepping != cpu->step_enabled) {
        cpu->step_enabled = cpu->stepping;
        WRITE_SYSREG(mdscr_el1, cpu->stepping);
    }
}

/*
 * EL0 is between two x86 instructions or not, depending on where the interrupt
 * came.  In the middle of one it goes on step by step.
 */
static void stop_at_boundary(void)
{
    uint64_t rip;

    cpu->stepping = false;
    if (!cpu->stop_wanted && !cpu->irq_waiting) {
        return;
    }
    if (!boundary_find(cpu->s.elr, &rip)) {
        /* Also with IF clear: this may be an STI that has not seen it. */
        cpu->stepping = true;
        return;
    }
    cpu->steps = 0;
    if (cpu->stop_wanted || (cpu->kernel->rflags & FL_IF)) {
        go_to(rip);
    }
}

/* Every way back to EL0 ends here. */
static void leave(void)
{
    if (!cpu->at_boundary && (READ_SYSREG(isr_el1) & ISR_I)) {
        /* The rest of the instruction, and then what the host wants */
        irq_poll(false);
        stop_at_boundary();
    }
    while (cpu->at_boundary) {
        uint64_t rip = cpu->rip;

        events_check();
        if (cpu->rip == rip) {
            code_goto(rip);
        }
    }
    step_update();
}

/* ---- Entries, from entry.S ---- */

void monitor_sync(void)
{
    uint32_t ec = cpu->s.esr >> 26, number;

    cpu->pc = ec == EC_SVC ? cpu->s.elr - 4 : cpu->s.elr;
    if (ec != EC_UNKNOWN) {
        cpu->fetched_again = 0;
    }
    switch (ec) {
    case EC_SVC:
        number = cpu->s.esr & 0xffff;
        if (number < SVC_COUNT && (SVC_WITH_NEXT >> number & 1)) {
            cpu->s.elr += 4;
        }
        switch (number) {
        case SVC_MISS:
            code_miss();
            break;
        case SVC_LINK:
            code_link();
            break;
        case SVC_DEAD:
            code_dead();
            break;
        case SVC_SYSCALL:
            do_syscall();
            break;
        case SVC_SYSRET:
            do_sysret();
            break;
        case SVC_SYSENTER:
            do_sysenter();
            break;
        case SVC_SYSEXIT:
            do_sysexit();
            break;
        case SVC_IRET:
            do_iret();
            break;
        case SVC_INT:
            do_int(cpu->s.x[R_S1], false);
            break;
        case SVC_INT3:
            do_int(0, true);
            break;
        case SVC_FAR:
            do_far();
            break;
        default:
            system_request(number);
            break;
        }
        break;
    case EC_DATA_ABORT:
        mmu_fault();
        break;
    case EC_STEP:
        if (++cpu->steps > MAX_STEPS) {
            /*
             * There is always a boundary within a few hundred, unless EL0
             * runs something that is not the start of a block.
             */
            cpu->steps = 0;
            fall_back(rip_here(), cpu->s.elr);
        }
        if (boundary_find(cpu->s.elr, &cpu->rip)) {
            /* If it is for this instruction it has just been set. */
            if (cpu->shadow_running ||
                cpu->kernel->shadow_rip != cpu->rip) {
                shadow_set(NO_SHADOW);
            }
            stop_at_boundary();
        }
        break;
    case EC_FP:
        if (!(cpu->s.cr0 & CR0_TS) || (cpu->s.cr0 & CR0_EM) ||
            !(cpu->s.cr0 & CR0_MP)) {
            /* MXCSR, or what is different for some instructions */
            fall_back(rip_here(), cpu->page->mxcsr);
        }
        raise(EXC_NM, rip_here());
        break;
    case EC_FP_EXC:
        fp_exception();
        break;
    case EC_INSN_ABORT:
    case EC_PC_ALIGN:
        /* An empty entry of a lookup table matches address 0. */
        go_to(cpu->s.x[R_S0]);
        break;
    case EC_UNKNOWN:
        if (cpu->s.elr - (PRIV_VA + OFF_CODE) < CODE_BYTES &&
            *(volatile uint32_t *)cpu->s.elr &&
            cpu->fetched_again != cpu->s.elr) {
            /*
             * It was fetched before it was written.  ERET synchronizes, so
             * once is enough, unless EL0 has jumped to what is no code.
             */
            cpu->fetched_again = cpu->s.elr;
            break;
        }
        /* fall through */
    default:
        /* The translator emits nothing that comes here. */
        raise(EXC_UD, rip_here());
        break;
    }
    leave();
}

void monitor_irq(void)
{
    cpu->pc = cpu->s.elr;
    cpu->fetched_again = 0;
    irq_poll(false);
    stop_at_boundary();
    leave();
}

/* An exception at EL1, or an SError */
void monitor_unexpected(void)
{
    cpu->s.esr = READ_SYSREG(esr_el1);
    cpu->s.far = READ_SYSREG(far_el1);
    bug(READ_SYSREG(elr_el1));
}

/*
 * The host starts a vCPU here, for the first time or after CALL_EXIT, with new
 * contents of cpu->s.  The stack is empty.
 */
void monitor_start(void)
{
    bool first = cpu->page == NULL;

    if (first) {
        char *pages = PRIV(OFF_PAGES + cpu->s.index * PAGES_SLOT);

        cpu->page = (CpuPage *)(pages + WINDOW_CPU);
        cpu->clock = (ClockPage *)(pages + WINDOW_CLOCK);
        cpu->kernel = (KernelPage *)(pages + WINDOW_KERNEL);
    }
    if (cpu->s.fresh) {
        cpu->s.fresh = 0;
        /* EL0 may read CNTVCT_EL0, and nothing else of the timers. */
        WRITE_SYSREG(cntkctl_el1, 2);
        WRITE_SYSREG(mdscr_el1, 0);
        cpu->step_enabled = false;
    }
    if (first || cpu->s.memory_changed) {
        mmu_reset();
    }
    cpu->s.memory_changed = 0;
    if (cpu->s.code_reset || first) {
        code_reset();
    }
    code_config_check();
    if (cpu->s.compat) {
        registers_truncate();
    }
    if (cpu->s.cpl == 3) {
        /* TCG can have done the return from the kernel. */
        scratch_clear();
    }
    if (cpu->s.tlb_flushed) {
        cpu->s.tlb_flushed = 0;
        mmu_flush_all();
    }
    cpu->space = NULL;
    cpu->stepping = false;
    cpu->stop_wanted = false;
    cpu->kernel->irq_below_tpr = 0;
    /* This costs one call if there is none. */
    irq_waiting_set(true);
    cpu->s.spsr &= SPSR_NZCV | SPSR_SS;
    WRITE_SYSREG(sp_el0, HVDBT_WINDOW);
    cpu->s.x[R_LOOKUP] = HVDBT_WINDOW + WINDOW_LOOKUP;
    rflags_set(cpu->s.rflags);
    mxcsr_set(cpu->s.mxcsr);
    fpu_trap_update();
    kernel_page_update();
    selectors_publish();
    mmu_activate();
    shadow_set(cpu->s.irq_shadow ? cpu->s.rip : NO_SHADOW);
    go_to(cpu->s.rip);
    leave();
}
