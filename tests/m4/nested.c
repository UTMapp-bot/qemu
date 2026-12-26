/*
 * Checks of nested virtualization for QEMU's virt machine, without an OS.
 *
 * Starts at EL2, runs small guests at EL1 below it and prints one line per
 * check. Needs -M virt,virtualization=on,gic-version=3. Without
 * virtualization=on only the checks that work at EL1 are made.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdint.h>
typedef uint64_t u64;
typedef uint32_t u32;

#define str_(x) #x
#define rd(r) ({ u64 v_; asm volatile("mrs %0, " str_(r) : "=r"(v_)); v_; })
#define wr(r, x) asm volatile("msr " str_(r) ", %0\n isb" : : "r"((u64)(x)))

#define ICC_PMR     S3_0_C4_C6_0
#define ICC_IAR1    S3_0_C12_C12_0
#define ICC_EOIR1   S3_0_C12_C12_1
#define ICC_SRE_EL1 S3_0_C12_C12_5
#define ICC_IGRPEN1 S3_0_C12_C12_7
#define ICC_SRE_EL2 S3_4_C12_C9_5
#define ICH_HCR     S3_4_C12_C11_0
#define ICH_VTR     S3_4_C12_C11_1
#define ICH_VMCR    S3_4_C12_C11_7
#define ICH_LR0     S3_4_C12_C12_0

extern u64 run_l2(void *fn, u64 arg, u64 spsr, void *sp);
extern void l2_return(u64 x0) __attribute__((noreturn));
extern char l2_vectors[];
extern volatile u64 l2_esr, l2_irq;

static u64 s2_table[512] __attribute__((aligned(4096)));
static char l2_stack[16384] __attribute__((aligned(16)));
static volatile u32 *const gicd = (void *)0x08000000;
static volatile u32 *const gicr = (void *)0x080A0000;
static volatile u32 *const flash = (void *)0x04000000;

static int el, failed;
static volatile u64 undef_vec, undef_esr;
static volatile u64 own_hvc;
static volatile int irqs, last_irq, unexpected;

static void outc(char c) { *(volatile u32 *)0x09000000 = c; }
static void outs(const char *s) { while (*s) outc(*s++); }
static void outx(u64 v)
{
    outs("0x");
    for (int i = 60; i >= 0; i -= 4) {
        if (!i || v >> i) {
            outc("0123456789abcdef"[(v >> i) & 15]);
        }
    }
}

static void check(const char *name, u64 got, u64 want)
{
    outs(got == want ? "ok      " : "FAILED  ");
    failed += got != want;
    outs(name);
    if (got != want) {
        outs(": got "); outx(got); outs(", expected "); outx(want);
    }
    outc('\n');
}
static void info(const char *name, u64 v)
{
    outs("info    "); outs(name); outc(' '); outx(v); outc('\n');
}

void trap(u64 vec, u64 *regs)
{
    u64 esr;

    if ((vec & 3) == 1) {
        u64 iar = rd(ICC_IAR1) & 0xffffff;

        irqs++;
        last_irq = iar;
        switch (iar) {
        case 26: wr(cnthp_ctl_el2, 0); break;
        case 27: wr(cntv_ctl_el0, 0); break;
        case 30: wr(cntp_ctl_el0, 0); break;
        }
        if (iar < 1020) {
            wr(ICC_EOIR1, iar);
        }
        return;
    }
    esr = el == 2 ? rd(esr_el2) : rd(esr_el1);
    if (vec == 8 && esr >> 26 == 0x16) {
        l2_return(regs[0]);
    }
    if (vec == 4 && esr >> 26 == 0x16) {
        own_hvc = esr & 0xffff;                 /* returns behind the HVC */
        return;
    }
    if (esr >> 26 == 0) {
        undef_vec = vec;
        undef_esr = esr;
    } else if (unexpected++ < 5) {
        outs("unexpected exception, vector "); outx(vec);
        outs(" ESR "); outx(esr);
        outs(" ELR "); outx(el == 2 ? rd(elr_el2) : rd(elr_el1));
        outs(" FAR "); outx(el == 2 ? rd(far_el2) : rd(far_el1));
        outc('\n');
    }
    if (el == 2) {
        wr(elr_el2, rd(elr_el2) + 4);
    } else {
        wr(elr_el1, rd(elr_el1) + 4);
    }
}

#define HVC(x) do { register u64 x0_ asm("x0") = (x); \
                    asm volatile("hvc #1" : "+r"(x0_)); } while (0)

/* ---- code that also runs at EL1 below us ---- */

/* The flash is mapped to read it, and unmapped when it is given a command */
static u64 flash_check(void)
{
    u64 r = 0;

    flash[0] = 0x00ff00ff;
    for (int i = 0; i < 20; i++) {
        u32 array = flash[0], status, again;

        flash[0] = 0x00700070;                  /* read status register */
        status = flash[0];
        flash[0] = 0x00ff00ff;                  /* read array */
        again = flash[0];
        r += (status != 0x00800080) + (again != array) * 0x100;
    }
    return r;
}

static void l2_hello(u64 arg) { HVC(arg + 1); }
static void l2_flash(u64 arg) { HVC(flash_check()); }
static void l2_undef(u64 arg)
{
    l2_esr = ~0ull;
    asm volatile("mrs x9, S3_3_C15_C0_0" : : : "x9");
    HVC(l2_esr >> 26);
}
static void l2_dcc(u64 arg)
{
    l2_esr = 0x1234;
    (void)rd(osdtrrx_el1); (void)rd(mdrar_el1);
    HVC(l2_esr);
}
static void l2_virq(u64 arg)
{
    u64 end = rd(cntpct_el0) + rd(cntfrq_el0);

    l2_irq = 0;
    wr(ICC_PMR, 0xff);
    wr(ICC_IGRPEN1, 1);
    asm volatile("msr daifclr, #2\n isb");
    while (!l2_irq && rd(cntpct_el0) < end) {
    }
    HVC(l2_irq);
}
/* wait for the physical interrupt that goes to EL2 */
static void l2_wait(u64 wfi)
{
    u64 start = rd(cntpct_el0), end = start + rd(cntfrq_el0);

    while (!irqs && rd(cntpct_el0) < end) {
        if (wfi) {
            asm volatile("wfi");
        }
    }
    HVC((rd(cntpct_el0) - start) * 1000 / rd(cntfrq_el0));
}

#define L2(fn, arg) run_l2(fn, arg, 0x3c5, l2_stack + sizeof(l2_stack))

/* ---- */

static void gic_init(void)
{
    if (el == 2) {
        wr(ICC_SRE_EL2, 0xf);
    }
    wr(ICC_SRE_EL1, 7);
    gicd[0] = 0x37;
    gicr[0x14 / 4] &= ~2u;
    while (gicr[0x14 / 4] & 4) {
    }
    gicr[(0x10000 + 0x80) / 4] = ~0u;                       /* group 1 */
    gicr[(0x10000 + 0x100) / 4] = 1u << 26 | 1u << 27 | 1u << 30;
    wr(ICC_PMR, 0xff);
    wr(ICC_IGRPEN1, 1);
}

#define TIMER_START(t) do { \
        irqs = 0; last_irq = 0; \
        wr(t##_cval_REG, rd(t##_cnt_REG) + rd(cntfrq_el0) / 50); \
        wr(t##_ctl_REG, 1); \
    } while (0)
#define cntp_cval_REG cntp_cval_el0
#define cntp_ctl_REG  cntp_ctl_el0
#define cntp_cnt_REG  cntpct_el0
#define cntv_cval_REG cntv_cval_el0
#define cntv_ctl_REG  cntv_ctl_el0
#define cntv_cnt_REG  cntvct_el0
#define cnthp_cval_REG cnthp_cval_el2
#define cnthp_ctl_REG  cnthp_ctl_el2
#define cnthp_cnt_REG  cntpct_el0

/* Each check has a time limit when it polls. A WFI that never ends hangs. */
static void wait_here(int wfi)
{
    u64 end = rd(cntpct_el0) + rd(cntfrq_el0);

    asm volatile("msr daifclr, #2\n isb");
    while (!irqs && rd(cntpct_el0) < end) {
        if (wfi) {
            asm volatile("wfi");
        }
    }
    asm volatile("msr daifset, #2\n isb");
}

void cmain(void)
{
    u64 p, v;

    el = rd(CurrentEL) >> 2;
    info("exception level", el);
    info("ID_AA64PFR0_EL1", rd(id_aa64pfr0_el1));
    info("ID_AA64DFR0_EL1", rd(id_aa64dfr0_el1));
    info("ID_AA64MMFR1_EL1", rd(id_aa64mmfr1_el1));
    info("PMCR_EL0.N", rd(pmcr_el0) >> 11 & 31);
    if (el == 2) {
        check("ID_AA64PFR0_EL1.EL2 is set",
              (rd(id_aa64pfr0_el1) >> 8 & 15) != 0, 1);
        wr(cntvoff_el2, 0);
        wr(cnthctl_el2, 3);
        wr(cptr_el2, 0x33ff);
    }
    v = rd(cntvct_el0);
    p = rd(cntpct_el0);
    check("physical and virtual counter agree",
          p - v < rd(cntfrq_el0) / 100, 1);

    undef_vec = ~0ull;
    asm volatile("mrs x9, S3_3_C15_C0_0" : : : "x9");
    check("undefined register is taken to this EL", undef_vec, 4);
    check("flash commands at this EL", flash_check(), 0);

    gic_init();
    if (el == 2) {
        wr(hcr_el2, 1ull << 31 | 1 << 4 | 1 << 3);   /* RW, IMO, FMO */
    }
    for (int wfi = 0; wfi < 2; wfi++) {
        outs(wfi ? "info    now with WFI, stops here when it never ends\n" :
                   "info    now polling\n");
        TIMER_START(cntp);
        wait_here(wfi);
        check("EL1 physical timer interrupt", last_irq, 30);
        wr(cntp_ctl_el0, 0);
        TIMER_START(cntv);
        wait_here(wfi);
        check("EL1 virtual timer interrupt", last_irq, 27);
        wr(cntv_ctl_el0, 0);
        if (el == 2) {
            TIMER_START(cnthp);
            wait_here(wfi);
            check("EL2 physical timer interrupt", last_irq, 26);
            wr(cnthp_ctl_el2, 0);
        }
    }
    if (el != 2) {
        goto out;
    }

    /* A 1:1 stage 2 of 1 GiB blocks: devices, and 1 GiB of RAM */
    s2_table[0] = 0ull << 30 | 1 << 10 | 3 << 6 | 1 << 2 | 1;
    s2_table[1] = 1ull << 30 | 1 << 10 | 3 << 8 | 3 << 6 | 15 << 2 | 1;
    wr(vtcr_el2, 0x80000000 | 1 << 16 | 3 << 12 | 1 << 10 | 1 << 8 |
                 1 << 6 | 32);
    wr(vttbr_el2, (u64)s2_table | 1ull << 48);
    wr(vbar_el1, l2_vectors);
    wr(sctlr_el1, 0x30d00800);
    wr(cpacr_el1, 3 << 20);
    wr(vpidr_el2, rd(midr_el1));
    wr(vmpidr_el2, rd(mpidr_el1));
    wr(hcr_el2, 1ull << 31 | 1 << 4 | 1 << 3 | 1);   /* RW, IMO, FMO, VM */
    asm volatile("dsb ish\n tlbi vmalls12e1is\n dsb ish\n isb");

    asm volatile("hvc #0x123");
    check("HVC at EL2 is taken to EL2", own_hvc, 0x123);
    check("guest runs", L2(l2_hello, 41), 42);
    check("undefined register in the guest", L2(l2_undef, 0), 0);
    check("debug registers in the guest", L2(l2_dcc, 0), 0x1234);
    check("flash commands in the guest (stage 2 unmaps are seen)",
          L2(l2_flash, 0), 0);
    check("flash commands at EL2 afterwards", flash_check(), 0);

    for (int wfi = 0; wfi < 2; wfi++) {
        outs(wfi ? "info    guest with WFI, stops here when it never ends\n" :
                   "info    guest polling\n");
        TIMER_START(cntp);
        info("ms in the guest", L2(l2_wait, wfi));
        check("physical timer interrupts the guest", last_irq, 30);
        wr(cntp_ctl_el0, 0);
        TIMER_START(cntv);
        info("ms in the guest", L2(l2_wait, wfi));
        check("virtual timer interrupts the guest", last_irq, 27);
        wr(cntv_ctl_el0, 0);
        TIMER_START(cnthp);
        info("ms in the guest", L2(l2_wait, wfi));
        check("EL2 timer interrupts the guest", last_irq, 26);
        wr(cnthp_ctl_el2, 0);
    }

    info("ICH_VTR_EL2", rd(ICH_VTR));
    wr(ICH_VMCR, 0);
    wr(ICH_LR0, 1ull << 62 | 1ull << 60 | 0x80ull << 48 | 40);  /* pending */
    wr(ICH_HCR, 1);
    check("virtual interrupt from a list register", L2(l2_virq, 0), 40);
    check("list register is empty again", rd(ICH_LR0) >> 62, 0);
    wr(ICH_HCR, 0);
out:
    check("no unexpected exceptions", unexpected, 0);
    outs(failed ? "RESULT  FAILED\n" : "RESULT  passed\n");
    {
        register u64 x0 asm("x0") = 0x84000008;     /* PSCI SYSTEM_OFF */
        if (el == 2) {
            asm volatile("smc #0" : "+r"(x0));
        } else {
            asm volatile("hvc #0" : "+r"(x0));
        }
    }
}
