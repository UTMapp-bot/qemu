/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * What rcg-test.h needs of the machine for the tests of 64-bit code. It
 * includes this twice: first for the code that runs a case, then, with
 * RCG_MACHINE_INIT defined, for what sets the machine up.
 */

#ifndef RCG_MACHINE_INIT

asm(
    /*
     * Keep the caller's registers, then load the case's, with XMM0 to XMM3
     * if xmm is not 0 (and MXCSR with floating-point values) and the upper
     * halves of YMM0 to YMM3 if ymm is not 0. POPF ends the TB, so the
     * case's instruction starts the next one. The code from the XMM loads
     * to the last SETcc starts on a 512-byte boundary and fits in 512
     * bytes, so that the instruction and the SETcc after it are never split
     * across a page, which would end the TB between them. The XMM and YMM
     * loads and stores are left out of the other cases to keep that true.
     */
    "    .macro rcg_enter xmm ymm\n"
    "    mov %rbx, rcg_host+3*8(%rip)\n"
    "    mov %rsp, rcg_host+4*8(%rip)\n"
    "    mov %rbp, rcg_host+5*8(%rip)\n"
    "    mov %r12, rcg_host+12*8(%rip)\n"
    "    mov %r13, rcg_host+13*8(%rip)\n"
    "    mov %r14, rcg_host+14*8(%rip)\n"
    "    mov %r15, rcg_host+15*8(%rip)\n"
    "    pushq rcg_in+16*8(%rip)\n"
    "    .balign 512\n"
    "    .if \\xmm\n"
    "    movdqu rcg_in+152(%rip), %xmm0\n"
    "    movdqu rcg_in+168(%rip), %xmm1\n"
    "    movdqu rcg_in+184(%rip), %xmm2\n"
    "    movdqu rcg_in+200(%rip), %xmm3\n"
    "    .ifge \\xmm-2\n"
    "    ldmxcsr rcg_in+216(%rip)\n"
    "    .endif\n"
    "    .endif\n"
    "    .if \\ymm\n"
    "    vinsertf128 $1, rcg_in+224(%rip), %ymm0, %ymm0\n"
    "    vinsertf128 $1, rcg_in+240(%rip), %ymm1, %ymm1\n"
    "    vinsertf128 $1, rcg_in+256(%rip), %ymm2, %ymm2\n"
    "    vinsertf128 $1, rcg_in+272(%rip), %ymm3, %ymm3\n"
    "    .endif\n"
    "    popfq\n"
    "    mov rcg_in+0*8(%rip), %rax\n"
    "    mov rcg_in+1*8(%rip), %rcx\n"
    "    mov rcg_in+2*8(%rip), %rdx\n"
    "    mov rcg_in+3*8(%rip), %rbx\n"
    "    mov rcg_in+4*8(%rip), %rsp\n"
    "    mov rcg_in+5*8(%rip), %rbp\n"
    "    mov rcg_in+6*8(%rip), %rsi\n"
    "    mov rcg_in+7*8(%rip), %rdi\n"
    "    mov rcg_in+8*8(%rip), %r8\n"
    "    mov rcg_in+9*8(%rip), %r9\n"
    "    mov rcg_in+10*8(%rip), %r10\n"
    "    mov rcg_in+11*8(%rip), %r11\n"
    "    mov rcg_in+12*8(%rip), %r12\n"
    "    mov rcg_in+13*8(%rip), %r13\n"
    "    mov rcg_in+14*8(%rip), %r14\n"
    "    mov rcg_in+15*8(%rip), %r15\n"
    "    .endm\n"

    /*
     * Store SETcc's results, the case's registers and flags, which SETcc
     * and MOV do not change, and XMM0 to XMM3 if xmm is not 0, with MXCSR
     * for floating-point values, and the upper halves of YMM0 to YMM3 if
     * ymm is not 0. Then return with the caller's registers.
     */
    "    .macro rcg_leave xmm ymm\n"
    "    seto rcg_out+17*8+0(%rip)\n"
    "    setno rcg_out+17*8+1(%rip)\n"
    "    setb rcg_out+17*8+2(%rip)\n"
    "    setae rcg_out+17*8+3(%rip)\n"
    "    sete rcg_out+17*8+4(%rip)\n"
    "    setne rcg_out+17*8+5(%rip)\n"
    "    setbe rcg_out+17*8+6(%rip)\n"
    "    seta rcg_out+17*8+7(%rip)\n"
    "    sets rcg_out+17*8+8(%rip)\n"
    "    setns rcg_out+17*8+9(%rip)\n"
    "    setp rcg_out+17*8+10(%rip)\n"
    "    setnp rcg_out+17*8+11(%rip)\n"
    "    setl rcg_out+17*8+12(%rip)\n"
    "    setge rcg_out+17*8+13(%rip)\n"
    "    setle rcg_out+17*8+14(%rip)\n"
    "    setg rcg_out+17*8+15(%rip)\n"
    "    mov %rsp, rcg_out+4*8(%rip)\n"
    "    mov rcg_host+4*8(%rip), %rsp\n"
    "    pushfq\n"
    "    popq rcg_out+16*8(%rip)\n"
    "    mov %rax, rcg_out+0*8(%rip)\n"
    "    mov %rcx, rcg_out+1*8(%rip)\n"
    "    mov %rdx, rcg_out+2*8(%rip)\n"
    "    mov %rbx, rcg_out+3*8(%rip)\n"
    "    mov %rbp, rcg_out+5*8(%rip)\n"
    "    mov %rsi, rcg_out+6*8(%rip)\n"
    "    mov %rdi, rcg_out+7*8(%rip)\n"
    "    mov %r8, rcg_out+8*8(%rip)\n"
    "    mov %r9, rcg_out+9*8(%rip)\n"
    "    mov %r10, rcg_out+10*8(%rip)\n"
    "    mov %r11, rcg_out+11*8(%rip)\n"
    "    mov %r12, rcg_out+12*8(%rip)\n"
    "    mov %r13, rcg_out+13*8(%rip)\n"
    "    mov %r14, rcg_out+14*8(%rip)\n"
    "    mov %r15, rcg_out+15*8(%rip)\n"
    "    .if \\xmm\n"
    "    movdqu %xmm0, rcg_out+152(%rip)\n"
    "    movdqu %xmm1, rcg_out+168(%rip)\n"
    "    movdqu %xmm2, rcg_out+184(%rip)\n"
    "    movdqu %xmm3, rcg_out+200(%rip)\n"
    "    .ifge \\xmm-2\n"
    "    stmxcsr rcg_out+216(%rip)\n"
    "    .endif\n"
    "    .endif\n"
    "    .if \\ymm\n"
    "    vextractf128 $1, %ymm0, rcg_out+224(%rip)\n"
    "    vextractf128 $1, %ymm1, rcg_out+240(%rip)\n"
    "    vextractf128 $1, %ymm2, rcg_out+256(%rip)\n"
    "    vextractf128 $1, %ymm3, rcg_out+272(%rip)\n"
    "    .endif\n"
    "    mov rcg_host+3*8(%rip), %rbx\n"
    "    mov rcg_host+5*8(%rip), %rbp\n"
    "    mov rcg_host+12*8(%rip), %r12\n"
    "    mov rcg_host+13*8(%rip), %r13\n"
    "    mov rcg_host+14*8(%rip), %r14\n"
    "    mov rcg_host+15*8(%rip), %r15\n"
    "    ret\n"
    "    .endm\n");

/*
 * A case's functions, name and name_sub, and in each the labels at the
 * start and end of its instructions: name_insn and name_end, name_sub_insn
 * and name_sub_end. An exception the first instruction raises points at
 * name_insn or name_sub_insn.
 * name_sub compares rcg_sub_in with 1 first, after loading the registers,
 * so that the instruction runs from the state a SUB leaves, in the same TB.
 * xmm is the case's xmm (see RCG_XMM_F64) and ymm its ymm.
 */
#define RCG_CASE(name, insn, xmm, ymm)                          \
    void name(void);                                            \
    void name##_sub(void);                                      \
    extern const char name##_insn[], name##_end[];              \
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
        "    cmpq $1, rcg_sub_in(%rip)\n"                       \
        "    .intel_syntax noprefix\n"                          \
        #name "_sub_insn:\n"                                    \
        "    " insn "\n"                                        \
        #name "_sub_end:\n"                                     \
        "    .att_syntax prefix\n"                              \
        "    rcg_leave " #xmm " " #ymm "\n"                     \
        "    .popsection\n");

/*
 * A case's function name_adc, with the labels name_adc_insn and
 * name_adc_end. It adds 1 to rcg_sub_in with ADC first, after loading the
 * registers, so that the instruction runs from the state an ADC leaves,
 * which uses cc_src2, in the same TB.
 */
#define RCG_ADC_CASE(name, insn, xmm, ymm)                      \
    void name##_adc(void);                                      \
    extern const char name##_adc_insn[], name##_adc_end[];      \
    asm("    .pushsection .text\n"                              \
        #name "_adc:\n"                                         \
        "    rcg_enter " #xmm " " #ymm "\n"                     \
        "    adcq $1, rcg_sub_in(%rip)\n"                       \
        "    .intel_syntax noprefix\n"                          \
        #name "_adc_insn:\n"                                    \
        "    " insn "\n"                                        \
        #name "_adc_end:\n"                                     \
        "    .att_syntax prefix\n"                              \
        "    rcg_leave " #xmm " " #ymm "\n"                     \
        "    .popsection\n");

/*
 * A case's function name_stc, with the labels name_stc_insn and
 * name_stc_end. It sets CF with STC first, after loading the registers,
 * so that the instruction runs from CC_OP_EFLAGS, with the flags in
 * cc_src, in the same TB.
 */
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

static inline void wrmsr(uint32_t msr, uint64_t v)
{
    asm volatile("wrmsr" : : "c"(msr), "a"((uint32_t)v),
                 "d"((uint32_t)(v >> 32)));
}

#define MSR_FS_BASE 0xc0000100
#define MSR_GS_BASE 0xc0000101

/*
 * Exceptions. Every vector below 32 goes, on a separate stack (IST1), to a
 * stub that pushes its number (and a zero where the CPU pushes no error
 * code), then to rcg_exception(), which each test defines to handle some
 * exceptions or none. One it does not handle stops the test with the
 * vector and RIP, rather than leaving it to triple-fault. With a separate
 * stack, the CPU's frame does not overwrite what is below the case's RSP.
 */
struct rcg_frame {
    uint64_t r[15];         /* RAX to R15, but RSP */
    uint64_t vector, error;
    uint64_t rip, cs, rflags, rsp, ss;
};

/* Returns true if the exception is handled and the instruction can resume. */
bool rcg_exception(struct rcg_frame *f);

void rcg_exception_entry(struct rcg_frame *f)
{
    if (!rcg_exception(f)) {
        ml_printf("FAIL: exception %ld (error %lx) at %lx\n", f->vector,
                  f->error, f->rip);
        asm volatile("outw %w0, $0xf4" : : "a"(1));
        for (;;) {
            asm volatile("hlt");
        }
    }
}

/* A stub, which pushes a zero unless v is a vector with an error code. */
#define RCG_STUB(v)                                                   \
    "rcg_vector_" #v ":\n"                                            \
    "    .if !(" #v " == 8 || (" #v " >= 10 && " #v " <= 14) || "     \
    #v " == 17 || " #v " == 21 || " #v " == 29 || " #v " == 30)\n"    \
    "    pushq $0\n"                                                  \
    "    .endif\n"                                                    \
    "    pushq $" #v "\n"                                             \
    "    jmp rcg_vector_common\n"

asm("    .pushsection .text\n"
    RCG_STUB(0) RCG_STUB(1) RCG_STUB(2) RCG_STUB(3) RCG_STUB(4)
    RCG_STUB(5) RCG_STUB(6) RCG_STUB(7) RCG_STUB(8) RCG_STUB(9)
    RCG_STUB(10) RCG_STUB(11) RCG_STUB(12) RCG_STUB(13) RCG_STUB(14)
    RCG_STUB(15) RCG_STUB(16) RCG_STUB(17) RCG_STUB(18) RCG_STUB(19)
    RCG_STUB(20) RCG_STUB(21) RCG_STUB(22) RCG_STUB(23) RCG_STUB(24)
    RCG_STUB(25) RCG_STUB(26) RCG_STUB(27) RCG_STUB(28) RCG_STUB(29)
    RCG_STUB(30) RCG_STUB(31)
    "rcg_vector_common:\n"
    "    push %r15\n    push %r14\n    push %r13\n    push %r12\n"
    "    push %r11\n    push %r10\n    push %r9\n    push %r8\n"
    "    push %rdi\n    push %rsi\n    push %rbp\n    push %rbx\n"
    "    push %rdx\n    push %rcx\n    push %rax\n"
    "    mov %rsp, %rdi\n"
    /*
     * Call with RSP 16-byte aligned, as the ABI wants. It already is, as the
     * stack's top is aligned and 22 quadwords follow, but this does not
     * depend on that.
     */
    "    mov %rsp, %rbx\n"
    "    and $-16, %rsp\n"
    "    call rcg_exception_entry\n"
    "    mov %rbx, %rsp\n"
    "    pop %rax\n    pop %rcx\n    pop %rdx\n    pop %rbx\n"
    "    pop %rbp\n    pop %rsi\n    pop %rdi\n    pop %r8\n"
    "    pop %r9\n    pop %r10\n    pop %r11\n    pop %r12\n"
    "    pop %r13\n    pop %r14\n    pop %r15\n"
    "    add $16, %rsp\n"
    "    iretq\n"
    "    .popsection\n"
    "    .pushsection .data\n"
    "    .balign 8\n"
    "rcg_vectors:\n"
    "    .quad rcg_vector_0, rcg_vector_1, rcg_vector_2, rcg_vector_3\n"
    "    .quad rcg_vector_4, rcg_vector_5, rcg_vector_6, rcg_vector_7\n"
    "    .quad rcg_vector_8, rcg_vector_9, rcg_vector_10, rcg_vector_11\n"
    "    .quad rcg_vector_12, rcg_vector_13, rcg_vector_14, rcg_vector_15\n"
    "    .quad rcg_vector_16, rcg_vector_17, rcg_vector_18, rcg_vector_19\n"
    "    .quad rcg_vector_20, rcg_vector_21, rcg_vector_22, rcg_vector_23\n"
    "    .quad rcg_vector_24, rcg_vector_25, rcg_vector_26, rcg_vector_27\n"
    "    .quad rcg_vector_28, rcg_vector_29, rcg_vector_30, rcg_vector_31\n"
    "    .popsection\n");

extern const uint64_t rcg_vectors[32];

static uint64_t rcg_idt[32 * 2] __attribute__((aligned(16)));

/* A 64-bit TSS, for its IST1: the stack the exception stubs run on. */
static struct {
    uint32_t reserved0;
    uint64_t rsp[3];
    uint64_t reserved1;
    uint64_t ist[7];
    uint64_t reserved2;
    uint16_t reserved3;
    uint16_t iomap;
} __attribute__((packed, aligned(16))) rcg_tss;

static uint8_t rcg_ist_stack[16384] __attribute__((aligned(16)));

/* boot.S's GDT, copied, and the TSS's descriptor after it. */
static uint64_t rcg_gdt[16] __attribute__((aligned(16)));

/* The page directory that maps RCG_HI to RCG_MEM, with one 2 MiB page. */
static uint64_t rcg_hi_pd[512] __attribute__((aligned(4096)));

_Static_assert((RCG_MEM & 0x1fffff) == 0, "RCG_MEM is not 2 MiB aligned");

/* The end of the test binary, from kernel.ld. */
extern char __bss_en[];

struct rcg_table_reg {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed));

/* Loads a GDT that adds a TSS to boot.S's, with IST1 at rcg_ist_stack. */
static inline void rcg_init_tss(void)
{
    struct rcg_table_reg gdtr;
    uint64_t base = (uint64_t)&rcg_tss, limit = sizeof(rcg_tss) - 1;
    int n;

    asm volatile("sgdt %0" : "=m"(gdtr));
    n = (gdtr.limit + 1) / 8;
    for (int i = 0; i < n; i++) {
        rcg_gdt[i] = ((uint64_t *)gdtr.base)[i];
    }
    rcg_tss.ist[0] = (uint64_t)rcg_ist_stack + sizeof(rcg_ist_stack);
    rcg_tss.iomap = sizeof(rcg_tss);
    /* An available 64-bit TSS, present, in two descriptor slots. */
    rcg_gdt[n] = (limit & 0xffff) | (base & 0xffffff) << 16 | 0x89ull << 40 |
                 (limit >> 16 & 0xf) << 48 | (base >> 24 & 0xff) << 56;
    rcg_gdt[n + 1] = base >> 32;
    gdtr.limit = (n + 2) * 8 - 1;
    gdtr.base = (uint64_t)rcg_gdt;
    asm volatile("lgdt %0" : : "m"(gdtr));
    asm volatile("ltr %w0" : : "r"(n * 8));
}

/*
 * Maps RCG_HI to RCG_MEM through boot.S's page tables, whose PDP maps the
 * first 4 GiB and has the entry for the fifth free.
 */
static inline void rcg_init_hi(void)
{
    uint64_t cr3, *pml4, *pdp;

    asm volatile("mov %%cr3, %0" : "=r"(cr3));
    pml4 = (uint64_t *)(cr3 & ~0xfffull);
    pdp = (uint64_t *)(pml4[(RCG_HI >> 39) & 511] & ~0xfffull);
    /* Present, writable, 2 MiB. */
    rcg_hi_pd[0] = RCG_MEM | 0x83;
    pdp[(RCG_HI >> 30) & 511] = (uint64_t)rcg_hi_pd | 0x3;
    asm volatile("mov %0, %%cr3" : : "r"(cr3) : "memory");
}

/*
 * Points the first 32 vectors at the stubs, on IST1, maps RCG_HI, sets FS's
 * and GS's bases, and turns SSE and AVX on. Stops the test if the binary
 * reaches the cases' data, if the CPU lacks XSAVE or AVX (for the VEX
 * encodings), SSSE3 (for PALIGNR), SSE4.1 (for INSERTPS and the blends),
 * AVX2 (for the broadcasts and VPBLENDD), BMI1 (for SHLX, SHRX, SARX and
 * LZCNT), ABM (for TZCNT) or FMA (for the FMA ops), or if it lacks
 * XSAVEOPT, without which QEMU will not set CR4.OSXSAVE.
 */
static inline void rcg_init(void)
{
    uint64_t cr;
    uint32_t eax = 1, ebx, ecx = 0;
    uint16_t cs;
    struct rcg_table_reg idtr = { sizeof(rcg_idt) - 1, (uint64_t)rcg_idt };

    if ((uint64_t)__bss_en > RCG_MEM) {
        ml_printf("FAIL: the test binary ends at %lx, past RCG_MEM\n",
                  (uint64_t)__bss_en);
        asm volatile("outw %w0, $0xf4" : : "a"(1));
    }

    rcg_init_tss();
    asm volatile("mov %%cs, %0" : "=r"(cs));
    for (int v = 0; v < 32; v++) {
        uint64_t h = rcg_vectors[v];

        /* A present, ring-0 interrupt gate, on IST1. */
        rcg_idt[v * 2] = (h & 0xffff) | (uint64_t)cs << 16 |
                         0x8e01ull << 32 | (h >> 16 & 0xffff) << 48;
        rcg_idt[v * 2 + 1] = h >> 32;
    }
    asm volatile("lidt %0" : : "m"(idtr));
    rcg_init_hi();

    wrmsr(MSR_FS_BASE, RCG_FS_BASE);
    wrmsr(MSR_GS_BASE, RCG_GS_BASE);

    /* CR0.MP set and EM clear, CR4.OSFXSR and OSXMMEXCPT set. */
    asm volatile("mov %%cr0, %0" : "=r"(cr));
    asm volatile("mov %0, %%cr0" : : "r"((cr & ~4ull) | 2));
    asm volatile("mov %%cr4, %0" : "=r"(cr));
    asm volatile("mov %0, %%cr4" : : "r"(cr | 0x600));

    /*
     * Checks for XSAVE, AVX, SSSE3, SSE4.1, FMA, AVX2, BMI1 and ABM, then
     * sets CR4.OSXSAVE and enables x87, SSE and AVX in XCR0.
     */
    asm volatile("cpuid" : "+a"(eax), "+c"(ecx) : : "ebx", "edx");
    if (!(ecx & (1 << 26)) || !(ecx & (1 << 28))) {
        ml_printf("FAIL: the CPU has no XSAVE or AVX\n");
        asm volatile("outw %w0, $0xf4" : : "a"(1));
    }
    if (!(ecx & (1 << 9)) || !(ecx & (1 << 19)) || !(ecx & (1 << 12))) {
        ml_printf("FAIL: the CPU has no SSSE3, SSE4.1 or FMA\n");
        asm volatile("outw %w0, $0xf4" : : "a"(1));
    }
    eax = 7;
    ecx = 0;
    asm volatile("cpuid" : "+a"(eax), "=b"(ebx), "+c"(ecx) : : "edx");
    if (!(ebx & (1 << 5)) || !(ebx & (1 << 3))) {
        ml_printf("FAIL: the CPU has no AVX2 or BMI1\n");
        asm volatile("outw %w0, $0xf4" : : "a"(1));
    }
    eax = 0x80000001;
    asm volatile("cpuid" : "+a"(eax), "=c"(ecx) : : "ebx", "edx");
    if (!(ecx & (1 << 5))) {
        ml_printf("FAIL: the CPU has no ABM\n");
        asm volatile("outw %w0, $0xf4" : : "a"(1));
    }
    /*
     * QEMU treats CR4.OSXSAVE as reserved when CPUID leaf 0xD, subleaf 1
     * lists none of XSAVEOPT, XSAVEC, XGETBV1 and XSAVES, and setting it
     * loops on the MOV to CR4 instead of raising #GP.
     */
    eax = 0xd;
    ecx = 1;
    asm volatile("cpuid" : "+a"(eax), "+c"(ecx) : : "ebx", "edx");
    if (!(eax & 0xf)) {
        ml_printf("FAIL: the CPU has no XSAVEOPT\n");
        asm volatile("outw %w0, $0xf4" : : "a"(1));
    }
    asm volatile("mov %%cr4, %0" : "=r"(cr));
    asm volatile("mov %0, %%cr4" : : "r"(cr | 1ull << 18));
    asm volatile("xsetbv" : : "a"(7), "d"(0), "c"(0));
}

#endif /* RCG_MACHINE_INIT */
