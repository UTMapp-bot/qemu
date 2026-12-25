/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * What the RCG tests' rcg-test.h, which is in x86_64/system, needs of the
 * machine for the tests of 32-bit code. It includes this twice: first for the
 * code that runs a case, then, with RCG_MACHINE_INIT defined, for what sets
 * the machine up.
 */

#ifndef RCG_MACHINE_INIT

/*
 * The segments, by their place in the GDT, after boot.S's code and data
 * segments: FS and GS, the cases' stack segment if it has a base, and the
 * TSSs.
 */
#define RCG_SEL_DATA    0x10
#define RCG_SEL_FS      0x18
#define RCG_SEL_GS      0x20
#define RCG_SEL_SS      0x28
#define RCG_SEL_TSS     0x30

/*
 * With RCG_SEGMENTS, the cases run with a stack segment that has a base,
 * RCG_SS_BASE, so that the gadgets have to add those of the segments. Their
 * ESP is an offset in it.
 */
#ifdef RCG_SEGMENTS
uint16_t rcg_ss = RCG_SEL_SS, rcg_flat_ss = RCG_SEL_DATA;
#define RCG_LOAD_SS "    mov rcg_ss, %ss\n"
#define RCG_FLAT_SS "    mov rcg_flat_ss, %ss\n"
#else
#define RCG_LOAD_SS ""
#define RCG_FLAT_SS ""
#endif

asm(
    /*
     * As for 64-bit code: keep the caller's registers, then load the case's,
     * with XMM0 to XMM3 if xmm is not 0, and MXCSR with floating-point values.
     * The code from the XMM loads to the last SETcc starts on a 512-byte
     * boundary and fits in 512 bytes. There is no YMM register in the cases
     * of 32-bit code.
     */
    "    .macro rcg_enter xmm ymm\n"
    "    mov %ebx, rcg_host+3*4\n"
    "    mov %esp, rcg_host+4*4\n"
    "    mov %ebp, rcg_host+5*4\n"
    "    mov %esi, rcg_host+6*4\n"
    "    mov %edi, rcg_host+7*4\n"
    "    pushl rcg_in+8*4\n"
    "    .balign 512\n"
    "    .if \\xmm\n"
    "    movdqu rcg_in+56, %xmm0\n"
    "    movdqu rcg_in+72, %xmm1\n"
    "    movdqu rcg_in+88, %xmm2\n"
    "    movdqu rcg_in+104, %xmm3\n"
    "    .ifge \\xmm-2\n"
    "    ldmxcsr rcg_in+120\n"
    "    .endif\n"
    "    .endif\n"
    "    popfl\n"
    "    mov rcg_in+0*4, %eax\n"
    "    mov rcg_in+1*4, %ecx\n"
    "    mov rcg_in+2*4, %edx\n"
    "    mov rcg_in+3*4, %ebx\n"
    RCG_LOAD_SS
    "    mov rcg_in+4*4, %esp\n"
    "    mov rcg_in+5*4, %ebp\n"
    "    mov rcg_in+6*4, %esi\n"
    "    mov rcg_in+7*4, %edi\n"
    "    .endm\n"

    /* Store what the case leaves, and return with the caller's registers. */
    "    .macro rcg_leave xmm ymm\n"
    "    seto rcg_out+9*4+0\n"
    "    setno rcg_out+9*4+1\n"
    "    setb rcg_out+9*4+2\n"
    "    setae rcg_out+9*4+3\n"
    "    sete rcg_out+9*4+4\n"
    "    setne rcg_out+9*4+5\n"
    "    setbe rcg_out+9*4+6\n"
    "    seta rcg_out+9*4+7\n"
    "    sets rcg_out+9*4+8\n"
    "    setns rcg_out+9*4+9\n"
    "    setp rcg_out+9*4+10\n"
    "    setnp rcg_out+9*4+11\n"
    "    setl rcg_out+9*4+12\n"
    "    setge rcg_out+9*4+13\n"
    "    setle rcg_out+9*4+14\n"
    "    setg rcg_out+9*4+15\n"
    "    mov %esp, rcg_out+4*4\n"
    RCG_FLAT_SS
    "    mov rcg_host+4*4, %esp\n"
    "    pushfl\n"
    "    popl rcg_out+8*4\n"
    "    mov %eax, rcg_out+0*4\n"
    "    mov %ecx, rcg_out+1*4\n"
    "    mov %edx, rcg_out+2*4\n"
    "    mov %ebx, rcg_out+3*4\n"
    "    mov %ebp, rcg_out+5*4\n"
    "    mov %esi, rcg_out+6*4\n"
    "    mov %edi, rcg_out+7*4\n"
    "    .if \\xmm\n"
    "    movdqu %xmm0, rcg_out+56\n"
    "    movdqu %xmm1, rcg_out+72\n"
    "    movdqu %xmm2, rcg_out+88\n"
    "    movdqu %xmm3, rcg_out+104\n"
    "    .ifge \\xmm-2\n"
    "    stmxcsr rcg_out+120\n"
    "    .endif\n"
    "    .endif\n"
    "    mov rcg_host+3*4, %ebx\n"
    "    mov rcg_host+5*4, %ebp\n"
    "    mov rcg_host+6*4, %esi\n"
    "    mov rcg_host+7*4, %edi\n"
    "    ret\n"
    "    .endm\n");

/*
 * A case's functions, name and name_sub, and in each the labels at the start
 * and end of its instructions, as for 64-bit code. name_sub compares
 * rcg_sub_in with 1 first.
 */
#define RCG_CASE(name, insn, xmm, ymm)                          \
    void name(void);                                            \
    extern const char name##_insn[], name##_end[];              \
    void name##_sub(void);                                      \
    extern const char name##_sub_insn[], name##_sub_end[];      \
    asm("    .pushsection .text\n"                              \
        #name ":\n"                                             \
        "    rcg_enter " #xmm " " #ymm "\n"                     \
        "    .intel_syntax noprefix\n"                          \
        #name "_insn:\n"                                        \
        "    " insn "\n"                                        \
        #name "_end:\n"                                         \
        "    .att_syntax prefix\n"                              \
        "    rcg_leave " #xmm " " #ymm "\n"                     \
        #name "_sub:\n"                                         \
        "    rcg_enter " #xmm " " #ymm "\n"                     \
        "    cmpl $1, rcg_sub_in\n"                             \
        "    .intel_syntax noprefix\n"                          \
        #name "_sub_insn:\n"                                    \
        "    " insn "\n"                                        \
        #name "_sub_end:\n"                                     \
        "    .att_syntax prefix\n"                              \
        "    rcg_leave " #xmm " " #ymm "\n"                     \
        "    .popsection\n");

/* A case's function name_adc, which adds 1 to rcg_sub_in with ADC first. */
#define RCG_ADC_CASE(name, insn, xmm, ymm)                      \
    void name##_adc(void);                                      \
    extern const char name##_adc_insn[], name##_adc_end[];      \
    asm("    .pushsection .text\n"                              \
        #name "_adc:\n"                                         \
        "    rcg_enter " #xmm " " #ymm "\n"                     \
        "    adcl $1, rcg_sub_in\n"                             \
        "    .intel_syntax noprefix\n"                          \
        #name "_adc_insn:\n"                                    \
        "    " insn "\n"                                        \
        #name "_adc_end:\n"                                     \
        "    .att_syntax prefix\n"                              \
        "    rcg_leave " #xmm " " #ymm "\n"                     \
        "    .popsection\n");

/* A case's function name_stc, which sets CF with STC first. */
#define RCG_STC_CASE(name, insn, xmm, ymm)                      \
    void name##_stc(void);                                      \
    extern const char name##_stc_insn[], name##_stc_end[];      \
    asm("    .pushsection .text\n"                              \
        #name "_stc:\n"                                         \
        "    rcg_enter " #xmm " " #ymm "\n"                     \
        "    stc\n"                                             \
        "    .intel_syntax noprefix\n"                          \
        #name "_stc_insn:\n"                                    \
        "    " insn "\n"                                        \
        #name "_stc_end:\n"                                     \
        "    .att_syntax prefix\n"                              \
        "    rcg_leave " #xmm " " #ymm "\n"                     \
        "    .popsection\n");

#else /* RCG_MACHINE_INIT */

/*
 * Exceptions. In 32-bit code without another privilege level, the CPU pushes
 * an exception's frame on the stack that is in use, where a case may have its
 * operand or the end of a page. So those that a case can raise, and any
 * other, go to a task of their own: a task gate makes the CPU save everything
 * to the TSS of the test and switch to a TSS with another stack. The task
 * calls rcg_exception(), which each test defines to handle some exceptions or
 * none, and returns by IRET, which loads the registers from the test's TSS
 * again. One that is not handled stops the test.
 */
struct rcg_frame {
    rcg_reg r[RCG_NB_REGS - 1];     /* EAX to EDI, but ESP */
    rcg_reg vector, error;
    rcg_reg rip, cs, rflags, rsp, ss;
};

/* Returns true if the exception is handled and the instruction can resume. */
bool rcg_exception(struct rcg_frame *f);

struct rcg_tss {
    uint32_t link, esp0, ss0, esp1, ss1, esp2, ss2, cr3, eip, eflags;
    uint32_t r[8];
    uint32_t es, cs, ss, ds, fs, gs, ldt;
    uint16_t trap, iomap;
} __attribute__((aligned(16)));
_Static_assert(sizeof(struct rcg_tss) == 112, "a TSS has 104 bytes");

/* The test's TSS, then that of each exception. */
static struct rcg_tss rcg_main_tss, rcg_task_tss[32];
static uint8_t rcg_task_stack[32][4096] __attribute__((aligned(16)));

void rcg_task_entry(uint32_t vector, uint32_t error)
{
    const struct rcg_tss *t = &rcg_main_tss;
    struct rcg_frame f = {
        .vector = vector, .error = error, .rip = t->eip, .cs = t->cs,
        .rflags = t->eflags, .rsp = t->r[R_ESP], .ss = t->ss,
    };

    for (int i = 0; i < RCG_NB_REGS - 1; i++) {
        f.r[i] = t->r[i < R_ESP ? i : i + 1];
    }
    if (!rcg_exception(&f)) {
        ml_printf("FAIL: exception %d (error %x) at %lx\n", vector, error,
                  f.rip);
        asm volatile("outw %w0, $0xf4" : : "a"(1));
        for (;;) {
            asm volatile("hlt");
        }
    }
    rcg_main_tss.eip = f.rip;
}

/*
 * The task of vector v, which pushes a zero unless the CPU has pushed an
 * error code. IRET leaves the task after it, where the next exception with
 * this vector goes on.
 */
#define RCG_TASK(v)                                                     \
    "rcg_task_" #v ":\n"                                                \
    "    .if !(" #v " == 8 || (" #v " >= 10 && " #v " <= 14) || "       \
    #v " == 17 || " #v " == 21 || " #v " == 29 || " #v " == 30)\n"      \
    "    pushl $0\n"                                                    \
    "    .endif\n"                                                      \
    "    pushl $" #v "\n"                                               \
    "    cld\n"                                                         \
    "    call rcg_task_entry\n"                                         \
    "    add $8, %esp\n"                                                \
    "    iret\n"                                                        \
    "    jmp rcg_task_" #v "\n"

asm("    .pushsection .text\n"
    RCG_TASK(0) RCG_TASK(1) RCG_TASK(2) RCG_TASK(3) RCG_TASK(4)
    RCG_TASK(5) RCG_TASK(6) RCG_TASK(7) RCG_TASK(8) RCG_TASK(9)
    RCG_TASK(10) RCG_TASK(11) RCG_TASK(12) RCG_TASK(13) RCG_TASK(14)
    RCG_TASK(15) RCG_TASK(16) RCG_TASK(17) RCG_TASK(18) RCG_TASK(19)
    RCG_TASK(20) RCG_TASK(21) RCG_TASK(22) RCG_TASK(23) RCG_TASK(24)
    RCG_TASK(25) RCG_TASK(26) RCG_TASK(27) RCG_TASK(28) RCG_TASK(29)
    RCG_TASK(30) RCG_TASK(31)
    /*
     * A task switch sets CR0.TS, so that the first SSE instruction after it,
     * in the task or in the test, raises #NM. That one is an interrupt.
     */
    "rcg_nm:\n"
    "    clts\n"
    "    iret\n"
    "    .popsection\n"
    "    .pushsection .data\n"
    "    .balign 4\n"
    "rcg_tasks:\n"
    "    .long rcg_task_0, rcg_task_1, rcg_task_2, rcg_task_3\n"
    "    .long rcg_task_4, rcg_task_5, rcg_task_6, rcg_task_7\n"
    "    .long rcg_task_8, rcg_task_9, rcg_task_10, rcg_task_11\n"
    "    .long rcg_task_12, rcg_task_13, rcg_task_14, rcg_task_15\n"
    "    .long rcg_task_16, rcg_task_17, rcg_task_18, rcg_task_19\n"
    "    .long rcg_task_20, rcg_task_21, rcg_task_22, rcg_task_23\n"
    "    .long rcg_task_24, rcg_task_25, rcg_task_26, rcg_task_27\n"
    "    .long rcg_task_28, rcg_task_29, rcg_task_30, rcg_task_31\n"
    "    .popsection\n");

extern const uint32_t rcg_tasks[32];
extern const char rcg_nm[];

static uint64_t rcg_idt[32] __attribute__((aligned(16)));

/* boot.S's GDT, copied, and the other segments after it. */
static uint64_t rcg_gdt[RCG_SEL_TSS / 8 + 1 + 32] __attribute__((aligned(16)));

/* The end of the test binary, from kernel.ld. */
extern char __bss_en[];

struct rcg_table_reg {
    uint16_t limit;
    uint32_t base;
} __attribute__((packed));

/* A descriptor: access is its type, and flags its bits 52 to 55. */
static inline uint64_t rcg_descriptor(uint32_t base, uint32_t limit,
                                      uint8_t access, uint8_t flags)
{
    return (limit & 0xffff) | (uint64_t)(base & 0xffffff) << 16 |
           (uint64_t)access << 40 | (uint64_t)(limit >> 16 & 0xf) << 48 |
           (uint64_t)flags << 52 | (uint64_t)(base >> 24) << 56;
}

/* The page tables for the tasks that exceptions switch to. */
static inline void rcg_set_task_cr3(uint32_t cr3)
{
    rcg_main_tss.cr3 = cr3;
    for (int v = 0; v < 32; v++) {
        rcg_task_tss[v].cr3 = cr3;
    }
}

static inline void rcg_init_tasks(void)
{
    struct rcg_table_reg gdtr, idtr = {
        sizeof(rcg_idt) - 1, (uint32_t)rcg_idt
    };
    uint32_t nm = (uint32_t)rcg_nm;

    asm volatile("sgdt %0" : "=m"(gdtr));
    for (int i = 0; i < 3; i++) {
        rcg_gdt[i] = ((uint64_t *)gdtr.base)[i];
    }
    /* Writable data segments of 4 GiB. */
    rcg_gdt[RCG_SEL_FS / 8] = rcg_descriptor(RCG_FS_BASE, 0xfffff, 0x93, 0xc);
    rcg_gdt[RCG_SEL_GS / 8] = rcg_descriptor(RCG_GS_BASE, 0xfffff, 0x93, 0xc);
    rcg_gdt[RCG_SEL_SS / 8] = rcg_descriptor(RCG_SS_BASE, 0xfffff, 0x93, 0xc);

    /* TSSs, a task gate to each for the exceptions, but for #NM. */
    rcg_gdt[RCG_SEL_TSS / 8] = rcg_descriptor((uint32_t)&rcg_main_tss, 103,
                                              0x89, 0);
    for (int v = 0; v < 32; v++) {
        struct rcg_tss *t = &rcg_task_tss[v];
        int sel = RCG_SEL_TSS + 8 + v * 8;

        t->eip = rcg_tasks[v];
        t->eflags = 2;
        t->r[R_ESP] = (uint32_t)rcg_task_stack[v + 1];
        t->cs = 8;
        t->ss = t->ds = t->es = t->fs = t->gs = RCG_SEL_DATA;
        rcg_gdt[sel / 8] = rcg_descriptor((uint32_t)t, 103, 0x89, 0);
        rcg_idt[v] = (uint64_t)sel << 16 | 0x8500ull << 32;
    }
    rcg_idt[7] = (nm & 0xffff) | 8 << 16 | 0x8e00ull << 32 |
                 (uint64_t)(nm >> 16) << 48;

    gdtr.limit = sizeof(rcg_gdt) - 1;
    gdtr.base = (uint32_t)rcg_gdt;
    asm volatile("lgdt %0" : : "m"(gdtr));
    asm volatile("ltr %w0" : : "r"(RCG_SEL_TSS));
    asm volatile("lidt %0" : : "m"(idtr));
    asm volatile("mov %w0, %%fs\n\tmov %w1, %%gs"
                 : : "r"(RCG_SEL_FS), "r"(RCG_SEL_GS));
}

/*
 * Sets up exceptions and the segments, and turns SSE on. Stops the test if
 * the binary reaches the cases' data, or if the CPU lacks what the cases use:
 * SSSE3, SSE4.1, MOVBE, BMI1 or ABM.
 */
static inline void rcg_init(void)
{
    uint32_t cr, eax = 1, ebx, ecx = 0;

    if ((uint32_t)__bss_en > RCG_MEM) {
        ml_printf("FAIL: the test binary ends at %lx, past RCG_MEM\n",
                  (unsigned long)__bss_en);
        asm volatile("outw %w0, $0xf4" : : "a"(1));
    }
    rcg_init_tasks();

    /* CR0.MP set and EM clear, CR4.OSFXSR and OSXMMEXCPT set. */
    asm volatile("mov %%cr0, %0" : "=r"(cr));
    asm volatile("mov %0, %%cr0" : : "r"((cr & ~4u) | 2));
    asm volatile("mov %%cr4, %0" : "=r"(cr));
    asm volatile("mov %0, %%cr4" : : "r"(cr | 0x600));

    asm volatile("cpuid" : "+a"(eax), "+c"(ecx) : : "ebx", "edx");
    if (!(ecx & (1 << 9)) || !(ecx & (1 << 19)) || !(ecx & (1 << 22))) {
        ml_printf("FAIL: the CPU has no SSSE3, SSE4.1 or MOVBE\n");
        asm volatile("outw %w0, $0xf4" : : "a"(1));
    }
    eax = 7;
    ecx = 0;
    asm volatile("cpuid" : "+a"(eax), "=b"(ebx), "+c"(ecx) : : "edx");
    if (!(ebx & (1 << 3))) {
        ml_printf("FAIL: the CPU has no BMI1\n");
        asm volatile("outw %w0, $0xf4" : : "a"(1));
    }
    eax = 0x80000001;
    asm volatile("cpuid" : "+a"(eax), "=c"(ecx) : : "ebx", "edx");
    if (!(ecx & (1 << 5))) {
        ml_printf("FAIL: the CPU has no ABM\n");
        asm volatile("outw %w0, $0xf4" : : "a"(1));
    }
}

#endif /* RCG_MACHINE_INIT */
