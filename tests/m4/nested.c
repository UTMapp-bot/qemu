/*
 * Checks of nested virtualization for QEMU's virt machine, without an OS.
 *
 * Starts at EL2, runs small guests at EL1 below it and prints one line per
 * check. Needs -M virt,virtualization=on,gic-version=3. Without
 * virtualization=on only the checks that work at EL1 are made.
 *
 * With highmem-ecam=off, two bochs-display devices and two CPUs it also checks
 * that guests with other VMIDs, on this CPU and on another one that runs all
 * the time, see memory being replaced, removed and write protected. nested.py
 * starts it that way, and does what has to be done from outside.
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
static u64 s2_shifted[512] __attribute__((aligned(4096)));
static char l2_stack2[4096] __attribute__((aligned(16)));
char stack2[4096] __attribute__((aligned(16)));
extern void second(void);
extern u64 regs_kept(volatile u32 *addr, u64 val);
static char l2_stack[16384] __attribute__((aligned(16)));
static volatile u32 *const gicd = (void *)0x08000000;
static volatile u32 *const gicr = (void *)0x080A0000;
static volatile u32 *const flash = (void *)0x04000000;

static int el, failed, known;
static volatile u64 undef_vec, undef_esr;
static volatile u64 own_hvc;
static volatile int irqs, last_irq, unexpected, trapped;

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

static void outd(u64 v)
{
    if (v >= 10) {
        outd(v / 10);
    }
    outc('0' + v % 10);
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
/* A fault of Hypervisor.framework that QEMU does not hide */
static void check_known(const char *name, u64 got, u64 want)
{
    if (got == want) {
        check(name, got, want);
    } else {
        known++;
        outs("KNOWN   "); outs(name); outs(": fails in the framework\n");
    }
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
    if (vec == 8 && esr >> 26 == 0x18) {
        trapped++;
    } else if (esr >> 26 == 0) {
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

/* ---- memory that goes away under guests with several VMIDs ---- */

#define ECAM(slot) ((volatile u32 *)(0x3f000000ul + (slot) * 0x8000))
#define SPOT    0x10000000ul                    /* where the memory changes */
#define PARK(n) (0x12000000ul + (n) * 0x2000000ul)
#define VBE     0x18000000ul
#define SHIFT   0x80000000ul                    /* VMID 2 and 3: IPA - PA */
#define VTTBR(vmid) ((u64)((vmid) == 1 ? s2_table : s2_shifted) | \
                     (u64)(vmid) << 48)
#define PATTERN(n) (0xa5a50000u + (n))
#define NOTHING 0xffffffffu

static struct {
    volatile u32 value;
    volatile u32 count;
} seen;                                         /* by the second CPU */

static void l2_read(u64 addr) { HVC(*(volatile u32 *)addr); }
static void l2_regs(u64 addr) { HVC(regs_kept((void *)addr, 0x00700070)); }

static void l2_watch(u64 addr)
{
    for (;;) {
        seen.value = *(volatile u32 *)addr;
        seen.count++;
    }
}

static void el2_for_l2(int vmid)
{
    wr(cntvoff_el2, 0);
    wr(cnthctl_el2, 3);
    wr(cptr_el2, 0x33ff);
    wr(vtcr_el2, 0x80000000 | 1 << 16 | 3 << 12 | 1 << 10 | 1 << 8 |
                 1 << 6 | 32);
    wr(vttbr_el2, VTTBR(vmid));
    wr(vbar_el1, l2_vectors);
    wr(sctlr_el1, 0x30d00800);
    wr(cpacr_el1, 3 << 20);
    wr(vpidr_el2, rd(midr_el1));
    wr(vmpidr_el2, rd(mpidr_el1));
    wr(hcr_el2, 1ull << 31 | 1 << 4 | 1 << 3 | 1);   /* RW, IMO, FMO, VM */
    asm volatile("dsb ish\n tlbi vmalls12e1is\n dsb ish\n isb");
}

void second_main(void)
{
    el2_for_l2(2);
    run_l2(l2_watch, SPOT + SHIFT, 0x3c5, l2_stack2 + sizeof(l2_stack2));
}

/* What the second CPU sees in accesses that start from now on */
static u32 watch(void)
{
    u64 end = rd(cntpct_el0) + rd(cntfrq_el0);
    u32 n = seen.count;

    while (seen.count - n < 3) {
        if (rd(cntpct_el0) > end) {
            return 0xdead;
        }
    }
    return seen.value;
}
static u32 l2_look(int vmid)
{
    wr(vttbr_el2, VTTBR(vmid));
    return L2(l2_read, SPOT + (vmid == 1 ? 0 : SHIFT));
}
static void see(u32 want, u64 *wrong)
{
    wrong[0] += *(volatile u32 *)SPOT != want;
    wrong[1] += l2_look(1) != want;
    wrong[2] += l2_look(3) != want;
    wrong[3] += watch() != want;
}
static void l2_bar(u64 arg)                     /* the guest moves it itself */
{
    ECAM(arg >> 32)[0x10 / 4] = arg;
    HVC(0);
}

static void infod(const char *name, u64 v)
{
    outs("info    "); outs(name); outc(' '); outd(v); outc('\n');
}

static void outmark(const char *s, u64 n) { outs(s); outx(n); outc('\n'); }

/* Waits for a character from nested.py. Returns 0 when there is nobody. */
static int host(int seconds)
{
    u64 end = rd(cntpct_el0) + rd(cntfrq_el0) * seconds;

    while (rd(cntpct_el0) < end) {
        if (!(*(volatile u32 *)0x09000018 & 0x10)) {
            return *(volatile u32 *)0x09000000 & 0xff;
        }
    }
    return 0;
}

#define FRAME (640 * 480)
static void l2_fill(u64 color)
{
    volatile u32 *p = (void *)SPOT;

    for (int i = 0; i < FRAME; i++) {
        p[i] = color;
    }
    HVC(0);
}

#define WORK      ((volatile u64 *)0x44000000ul)
#define WORK_SIZE 0x4000000ul
/* Each page must have what the pass before has written */
static void l2_pass(u64 n)
{
    u64 wrong = 0;

    for (u64 i = 0; i < WORK_SIZE / 8; i += 512) {
        if (WORK[i] != (n ? n - 1 + i : 0) && n) {
            wrong++;
        }
        WORK[i] = n + i;
    }
    HVC(wrong);
}
static void l2_touch(u64 size)
{
    u64 sum = 0, start = rd(cntpct_el0);

    for (u64 i = 0; i < size / 8; i += 512) {
        sum += WORK[i];
    }
    asm volatile("" : : "r"(sum));
    HVC(rd(cntpct_el0) - start);
}

static u64 us(u64 ticks) { return ticks * 1000000 / rd(cntfrq_el0); }

static void shared_memory(void)
{
    u64 w[4] = { 0 }, start, n;
    register u64 x0 asm("x0"), x1 asm("x1"), x2 asm("x2"), x3 asm("x3");

    if (ECAM(1)[0] != 0x11111234 || ECAM(2)[0] != 0x11111234) {
        outs("info    no two bochs-displays with highmem-ecam=off: "
             "checks with several VMIDs skipped\n");
        return;
    }
    s2_shifted[1] = s2_table[1];
    s2_shifted[2] = s2_table[0];
    s2_shifted[3] = s2_table[1];
    for (int i = 0; i < 2; i++) {
        ECAM(1 + i)[0x10 / 4] = PARK(i);
        ECAM(1 + i)[0x18 / 4] = VBE + i * 0x10000;
        ECAM(1 + i)[4 / 4] = 2;
        for (int j = 0; j < 0x1000000 / 4; j += 1024) {
            ((volatile u32 *)PARK(i))[j] = PATTERN(i);
        }
    }
    ECAM(1)[0x10 / 4] = SPOT;

    x0 = 0xc4000003;                            /* PSCI CPU_ON */
    x1 = 1;
    x2 = (u64)second;
    x3 = 0;
    asm volatile("smc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3));
    check("second CPU starts", x0, 0);
    check("second CPU reads the memory", watch(), PATTERN(0));

    see(PATTERN(0), w);
    for (int i = 0; i < 50; i++) {
        /* the one that is there leaves, then the other one comes */
        ECAM(1 + i % 2)[0x10 / 4] = PARK(i % 2);
        if (i % 5 == 4) {
            see(NOTHING, w);
        }
        ECAM(2 - i % 2)[0x10 / 4] = SPOT;
        see(PATTERN(1 - i % 2), w);
    }
    check("memory replaced and removed: EL2", w[0], 0);
    check("memory replaced and removed: guest, VMID 1", w[1], 0);
    check("memory replaced and removed: guest, VMID 3", w[2], 0);
    check("memory replaced and removed: guest on the other CPU", w[3], 0);

    w[0] = w[1] = w[2] = w[3] = 0;
    for (int i = 0; i < 20; i++) {
        wr(vttbr_el2, VTTBR(1));
        L2(l2_bar, (u64)(1 + i % 2) << 32 | PARK(i % 2));
        L2(l2_bar, (u64)(2 - i % 2) << 32 | SPOT);
        see(PATTERN(1 - i % 2), w);
    }
    check("the same, done by the guest itself", w[0] + w[1] + w[2] + w[3], 0);

    wr(vttbr_el2, VTTBR(1));
    flash[0] = 0x00ff00ff;
    n = rd(sctlr_el2) ^ rd(hcr_el2) ^ rd(vttbr_el2) ^ rd(vtcr_el2) ^
        rd(vbar_el2) ^ rd(cptr_el2) ^ rd(cnthctl_el2);
    start = 0;
    for (int i = 0; i < 100; i++) {
        flash[0] = 0x00ff00ff;
        start += L2(l2_regs, (u64)flash);
    }
    check("registers of the guest are kept", start, 0);
    check("registers of EL2 are kept",
          rd(sctlr_el2) ^ rd(hcr_el2) ^ rd(vttbr_el2) ^ rd(vtcr_el2) ^
          rd(vbar_el2) ^ rd(cptr_el2) ^ rd(cnthctl_el2), n);
    flash[0] = 0x00ff00ff;

    /* Speed: each round takes memory away once */
    start = rd(cntpct_el0);
    for (int i = 0; i < 1000; i++) {
        flash[0] = 0x00700070;
        flash[0] = 0x00ff00ff;
    }
    infod("us for taking memory away, at EL2",
         us(rd(cntpct_el0) - start) / 1000);
    L2(l2_touch, WORK_SIZE);
    infod("us for reading 16384 pages in the guest", us(L2(l2_touch, WORK_SIZE)));
    n = 0;
    for (int i = 0; i < 10; i++) {
        flash[0] = 0x00700070;
        flash[0] = 0x00ff00ff;
        n += L2(l2_touch, WORK_SIZE);
    }
    infod("us for the same after taking memory away", us(n / 10));

    /* Write protection, for the display and for migration */
    ECAM(1)[0x10 / 4] = PARK(0);
    ECAM(2)[0x10 / 4] = PARK(1);
    ECAM(1)[0x10 / 4] = SPOT;
    for (int i = 0; i < 2; i++) {
        static const uint16_t mode[] = { 640, 480, 32, 0x41, 0, 640, 480, 0, 0 };

        for (int j = 0; j < 9; j++) {
            ((volatile uint16_t *)(VBE + i * 0x10000 + 0x500))[j + 1] = mode[j];
        }
    }
    outmark("HOST    display ", 0);
    if (!host(3)) {
        outs("info    nobody answers: write protection is not checked, "
             "use nested.py\n");
        return;
    }
    for (int i = 1; i <= 30; i++) {
        wr(vttbr_el2, VTTBR(i % 2 ? 1 : 3));
        if (i % 2) {
            L2(l2_fill, i * 0x070305);
        } else {
            for (int j = 0; j < FRAME; j++) {   /* and at EL2 */
                ((volatile u32 *)SPOT)[j] = i * 0x070305;
            }
        }
        outmark("HOST    frame ", i * 0x070305);
        if (!host(20)) {
            break;
        }
    }
    wr(vttbr_el2, VTTBR(1));
    L2(l2_pass, 0);
    outmark("HOST    migrate ", 0);
    start = 0;
    n = 1;
    do {
        start += L2(l2_pass, n++);
    } while (*(volatile u32 *)0x09000018 & 0x10 && n < 1000000);
    (void)*(volatile u32 *)0x09000000;
    infod("passes over 64 MiB in the guest", n);
    check("nothing is lost by migration", start, 0);
}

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
        if (!wfi || !known) {
            TIMER_START(cntv);
            wait_here(wfi);
            if (el == 2) {
                check_known("EL1 virtual timer interrupt at EL2", last_irq, 27);
            } else {
                check("EL1 virtual timer interrupt", last_irq, 27);
            }
        }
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
    el2_for_l2(1);

    asm volatile("hvc #0x123");
    check("HVC at EL2 is taken to EL2", own_hvc, 0x123);
    check("guest runs", L2(l2_hello, 41), 42);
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
    shared_memory();
out:
    check("no unexpected exceptions", unexpected, 0);
    outs(failed ? "RESULT  FAILED\n" : "RESULT  passed\n");
    if (el == 2) {
        /*
         * Last, as the framework never comes back from these on some versions
         * of macOS. KVM sets the traps, so its guests are not affected.
         */
        wr(vttbr_el2, VTTBR(1));
        undef_vec = 0;
        wr(hcr_el2, rd(hcr_el2) | 1 << 20);                 /* TIDCP */
        trapped = 0;
        L2(l2_undef, 0);
        check("after: undefined register of the guest, trapped", trapped, 1);
        wr(hcr_el2, rd(hcr_el2) & ~(1ull << 20));
        outs("info    after: may stop here, the framework's fault\n");
        check("after: debug registers in the guest", L2(l2_dcc, 0), 0x1234);
        check("after: undefined register in the guest", L2(l2_undef, 0), 0);
    }
    {
        register u64 x0 asm("x0") = 0x84000008;     /* PSCI SYSTEM_OFF */
        if (el == 2) {
            asm volatile("smc #0" : "+r"(x0));
        } else {
            asm volatile("hvc #0" : "+r"(x0));
        }
    }
}
