/*
 * A small kernel in the upper half of the address space, for tests of page
 * tables
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * It lets CPL 0 or CPL 3 do one access at a time, and tells how that ended.
 */
#ifndef PAGING_H
#define PAGING_H

#include <stdint.h>
#include <stdbool.h>
#include <minilib.h>

#define KERNEL          0xffff800000000000ULL   /* the first 4 GB of memory */
#define USER            0x0000008000000000ULL   /* 512 pages */
#define USER_HIGH       0xffffff8000000000ULL   /* the same */
#define OPS             (USER + 511 * 4096)     /* the page with op_*() */

#define P               1ULL
#define W               2ULL
#define U               4ULL
#define A               0x20ULL
#define D               0x40ULL
#define PS              0x80ULL
#define G               0x100ULL
#define RESERVED        (1ULL << 51)
#define NX              (1ULL << 63)
#define ADDR            0x000ffffffffff000ULL

/* Error code of #PF */
#define E_P             1
#define E_W             2
#define E_U             4
#define E_RSVD          8
#define E_I             16

#define CR0_WP          (1ULL << 16)
#define CR4_PGE         (1ULL << 7)
#define CR4_PCIDE       (1ULL << 17)
#define CR4_SMEP        (1ULL << 20)
#define CR3_NOFLUSH     (1ULL << 63)

#define KERNEL_CS       0x08
#define KERNEL_SS       0x10
#define USER_SS         0x1b
#define USER_CS         0x23
#define TSS             0x28

#define UD              6
#define SS              12
#define GP              13
#define PF              14
#define DONE            0x80

void *memset(void *d, int v, unsigned long n);

typedef uint64_t Table[512] __attribute__((aligned(4096)));

static Table pml4[2], pdpt_kernel, pdpt[2], pd[2], pt[2];
static uint8_t data[8][4096] __attribute__((aligned(4096)));
static uint8_t stacks[2][4096] __attribute__((aligned(16)));
static uint64_t gdt[8];
static uint32_t tss[26];
static struct {
    uint16_t offset0, cs, flags, offset1;
    uint32_t offset2, zero;
} idt[256];

static int failures;

/* What the last attempt ended with */
struct {
    uint64_t rax, rcx, rsi, rdi, vector, error, rip;
    uint64_t cr2;
    uint64_t rsp;               /* of attempt() */
} result;

/* For the compiler */
void *memset(void *d, int v, unsigned long n)
{
    volatile uint8_t *p = d;

    while (n--) {
        *p++ = v;
    }
    return d;
}

/* @seed: the state of the generator */
static inline uint32_t next_random(uint32_t *seed, uint32_t n)
{
    *seed = *seed * 1103515245 + 12345;
    return (*seed >> 13) % n;
}

/* ---- Attempts ---- */

void attempt_asm(uint64_t rip, uint64_t cs, uint64_t ss, uint64_t rdi,
                 uint64_t rsi, uint64_t rsp);
extern const char vectors[], ops[];

asm("    .text\n"
    /* Goes to an address, and returns with the next exception. */
    "attempt_asm:\n"
    "    push %rbx\n"
    "    push %rbp\n"
    "    push %r12\n"
    "    push %r13\n"
    "    push %r14\n"
    "    push %r15\n"
    "    mov %rsp, result+64(%rip)\n"
    "    push %rdx\n"
    "    push %r9\n"
    "    push $2\n"
    "    push %rsi\n"
    "    push %rdi\n"
    "    mov %rcx, %rdi\n"
    "    mov %r8, %rsi\n"
    "    mov $16, %ecx\n"
    "    cld\n"
    "    iretq\n"
    "exception:\n"
    "    cld\n"
    "    mov %rax, result+0(%rip)\n"
    "    mov %rcx, result+8(%rip)\n"
    "    mov %rsi, result+16(%rip)\n"
    "    mov %rdi, result+24(%rip)\n"
    "    pop result+32(%rip)\n"
    "    pop result+40(%rip)\n"
    "    pop result+48(%rip)\n"
    "    mov %cr2, %rax\n"
    "    mov %rax, result+56(%rip)\n"
    "    mov result+64(%rip), %rsp\n"
    "    pop %r15\n"
    "    pop %r14\n"
    "    pop %r13\n"
    "    pop %r12\n"
    "    pop %rbp\n"
    "    pop %rbx\n"
    "    ret\n"
    "    .balign 16\n"
    "vectors:\n"
    "    i = 0\n"
    "    .rept 256\n"
    "    .balign 16\n"
    "    .if i != 8 && (i < 10 || i > 14) && i != 17\n"
    "    push $0\n"
    "    .endif\n"
    "    push $i\n"
    "    jmp exception\n"
    "    i = i + 1\n"
    "    .endr\n"

    "    .balign 4096\n"
    "ops:\n"
#define OP(name, code) \
    "    .balign 32\n" #name ": " code "\n    int $0x80\n"
    OP(op_read, "mov (%rdi), %rax")
    OP(op_write, "mov %rsi, (%rdi)")
    OP(op_add, "lock addq $1, (%rdi)")
    OP(op_exec, "jmp *%rdi")
    OP(op_pop, "mov %rdi, %rsp\n pop %rax")
    OP(op_push, "mov %rdi, %rsp\n push %rsi")
    OP(op_read_rbp, "mov %rdi, %rbp\n mov (%rbp), %rax")
    OP(op_read_sse, "movups (%rdi), %xmm0")
    OP(op_write_sse, "movups %xmm0, (%rdi)")
    OP(op_copy, "rep movsb")
    OP(op_store, "mov %rsi, %rax\n rep stosb")
    OP(op_hlt, "hlt")
    OP(op_cli, "cli")
    OP(op_read_cr3, "mov %cr3, %rax")
    OP(op_write_cr3, "mov %rax, %cr3")
    OP(op_invlpg, "invlpg (%rdi)")
    OP(op_lgdt, "lgdt (%rdi)")
    OP(op_ltr, "ltr %ax")
    OP(op_rdmsr, "rdmsr")
    OP(op_wrmsr, "wrmsr")
    OP(op_swapgs, "swapgs")
    OP(op_in, "in $0x80, %al")
    OP(op_out, "out %al, $0x80")
    OP(op_clts, "clts")
    OP(op_sysret, "sysretq")
    OP(op_ud, "ud2")
    OP(op_int8, "int $8")
    OP(op_int14, "int $14")
    /* The write changes the instruction that follows. */
    OP(op_modify, "movb $2, 1f+1(%rip)\n 1: mov $1, %eax")
    "    .balign 4096\n");

extern const char op_read[], op_write[], op_add[], op_exec[], op_pop[],
    op_push[], op_read_rbp[], op_read_sse[], op_write_sse[], op_copy[],
    op_store[], op_hlt[], op_cli[], op_read_cr3[], op_write_cr3[], op_invlpg[],
    op_lgdt[], op_ltr[], op_rdmsr[], op_wrmsr[], op_swapgs[], op_in[], op_out[],
    op_clts[], op_sysret[], op_ud[], op_int8[],
    op_int14[], op_modify[];

static inline uint64_t phys(const volatile void *p)
{
    return (uint64_t)p & 0xffffffff;
}

static inline void *kernel(const volatile void *p)
{
    return (void *)(KERNEL + phys(p));
}

/* Lets CPL 3 or CPL 0 do one of the ops. */
static inline uint64_t attempt(const char *op, int cpl, uint64_t rdi,
                               uint64_t rsi)
{
    if (cpl) {
        attempt_asm(OPS + (phys(op) - phys(ops)), USER_CS, USER_SS, rdi, rsi,
                    OPS);
    } else {
        attempt_asm((uint64_t)kernel(op), KERNEL_CS, KERNEL_SS, rdi, rsi,
                    (uint64_t)kernel(stacks[1] + 2048));
    }
    return result.vector;
}

static inline void check(bool ok, const char *what, int cpl, uint64_t info)
{
    if (!ok) {
        failures++;
        if (failures < 20) {
            ml_printf("FAIL %s, CPL %d, 0x%lx: vector %d error 0x%lx "
                      "cr2 0x%lx rip 0x%lx\n", what, cpl, info,
                      (int)result.vector, result.error, result.cr2, result.rip);
        }
    }
}

/* ---- Registers ---- */

static inline uint64_t read_cr0(void)
{
    uint64_t v;

    asm volatile("mov %%cr0, %0" : "=r" (v));
    return v;
}

static inline uint64_t read_cr4(void)
{
    uint64_t v;

    asm volatile("mov %%cr4, %0" : "=r" (v));
    return v;
}

static inline void write_cr0(uint64_t v)
{
    asm volatile("mov %0, %%cr0" :: "r" (v) : "memory");
}

static inline void write_cr4(uint64_t v)
{
    asm volatile("mov %0, %%cr4" :: "r" (v) : "memory");
}

static inline void write_cr3(uint64_t v)
{
    asm volatile("mov %0, %%cr3" :: "r" (v) : "memory");
}

static inline void invlpg(uint64_t va)
{
    asm volatile("invlpg (%0)" :: "r" (va) : "memory");
}

static inline void invpcid(uint64_t type, uint64_t pcid, uint64_t va)
{
    uint64_t descriptor[2] = { pcid, va };

    asm volatile("invpcid %0, %1" :: "m" (descriptor), "r" (type) : "memory");
}

static inline void wrmsr(uint32_t msr, uint64_t v)
{
    asm volatile("wrmsr" :: "c" (msr), "a" ((uint32_t)v),
                 "d" ((uint32_t)(v >> 32)));
}

static inline uint64_t rdmsr(uint32_t msr)
{
    uint32_t a, d;

    asm volatile("rdmsr" : "=a" (a), "=d" (d) : "c" (msr));
    return a | (uint64_t)d << 32;
}

static inline void cpuid(uint32_t leaf, uint32_t *b, uint32_t *c)
{
    uint32_t a = leaf, d;

    *c = 0;
    asm volatile("cpuid" : "+a" (a), "=b" (*b), "+c" (*c), "=d" (d));
}

static inline uint32_t cpuid_edx(uint32_t leaf)
{
    uint32_t a = leaf, b, c = 0, d;

    asm volatile("cpuid" : "+a" (a), "=b" (b), "+c" (c), "=d" (d));
    return d;
}

/* Code that ends an attempt with this number in RAX: mov, int $0x80 */
static inline void write_code(uint64_t gpa, uint32_t n)
{
    volatile uint8_t *p = (volatile uint8_t *)(KERNEL + gpa);

    p[0] = 0xb8;
    *(volatile uint32_t *)(p + 1) = n;
    p[5] = 0xcd;
    p[6] = 0x80;
}

static inline void map(int space, int n, uint64_t entry)
{
    *(uint64_t *)kernel(&pt[space][n]) = entry;
    invlpg(USER + n * 4096);
}

/* ---- Setup ---- */

static inline void setup(void)
{
    uint64_t cr3, base = KERNEL + phys(tss);
    const uint64_t *boot;
    struct {
        uint16_t limit;
        uint64_t base;
    } __attribute__((packed)) r;

    /* The tables of boot.S map 4 GB, with all rights. */
    asm volatile("mov %%cr3, %0" : "=r" (cr3));
    boot = (const uint64_t *)(*(uint64_t *)(cr3 & ADDR) & ADDR);
    for (int i = 0; i < 4; i++) {
        pdpt_kernel[i] = boot[i] & ~U;
    }
    for (int i = 0; i < 2; i++) {
        /* The program has some absolute addresses. */
        pml4[i][0] = phys(pdpt_kernel) | P | W;
        pml4[i][256] = phys(pdpt_kernel) | P | W;
        pml4[i][1] = phys(pdpt[i]) | P | W | U;
        pml4[i][511] = phys(pdpt[i]) | P | W | U;
        pdpt[i][0] = phys(pd[i]) | P | W | U;
        pd[i][0] = phys(pt[i]) | P | W | U;
        pt[i][511] = phys(ops) | P | U;
    }
    wrmsr(0xc0000080, rdmsr(0xc0000080) | 1 << 11 | 1); /* EFER.NXE, SCE */
    write_cr0((read_cr0() & ~(3ULL << 2)) | CR0_WP);    /* EM, TS */
    write_cr4(read_cr4() | CR4_PGE | 3 << 9);           /* SSE */
    write_cr3(phys(pml4[0]));

    gdt[1] = 0x00af9b000000ffff;
    gdt[2] = 0x00cf93000000ffff;
    gdt[3] = 0x00cff3000000ffff;
    gdt[4] = 0x00affb000000ffff;
    gdt[5] = 0x0000890000000067 | (base & 0xffffff) << 16 |
             (base >> 24 & 0xff) << 56;
    gdt[6] = base >> 32;
    /* RSP0 and IST1 */
    for (int i = 0; i < 2; i++) {
        uint64_t top = KERNEL + phys(stacks[0] + 2048 * (i + 1));

        tss[i ? 9 : 1] = top;
        tss[i ? 10 : 2] = top >> 32;
    }
    tss[25] = sizeof(tss) << 16;                /* no I/O permissions */
    for (int i = 0; i < 256; i++) {
        uint64_t entry = KERNEL + phys(vectors) + 16 * i;

        idt[i].offset0 = entry;
        idt[i].offset1 = entry >> 16;
        idt[i].offset2 = entry >> 32;
        idt[i].cs = KERNEL_CS;
        /* A present gate, for CPL 3 if it is that of INT 0x80 */
        idt[i].flags = i == 0x80 ? 0xee00 : 0x8e01;
    }
    r.limit = sizeof(gdt) - 1;
    r.base = KERNEL + phys(gdt);
    asm volatile("lgdt %0" :: "m" (r));
    r.limit = sizeof(idt) - 1;
    r.base = KERNEL + phys(idt);
    asm volatile("lidt %0\n"
                 "ltr %w1\n"
                 "mov %2, %%ds\n"
                 "mov %2, %%es\n"
                 "mov %2, %%ss\n"
                 :: "m" (r), "r" (TSS), "r" (KERNEL_SS));
}

/*
 * From the addresses that the program is loaded at to those of the kernel, and
 * back, with the stack.  @op: add or sub
 */
#define KERNEL_HALF(op)                                                     \
    asm volatile("lea 1f(%%rip), %%rax\n"                                   \
                 op " %0, %%rax\n"                                          \
                 op " %0, %%rsp\n"                                          \
                 "jmp *%%rax\n"                                             \
                 "1:" :: "r" (KERNEL) : "rax", "memory")

#endif
