/*
 * More vCPUs for a program with paging.h
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef CPUS_H
#define CPUS_H

#include "paging.h"

#define MAX_CPUS        16
#define APIC            (KERNEL + 0xfee00000)
#define START           0x8000          /* of the other vCPUs, below 1 MB */

uint8_t cpu_stacks[MAX_CPUS][8192] __attribute__((aligned(16)));

/* Those that run.  cpu_main() has to add itself. */
static volatile int cpus = 1;

void cpu_main(uint64_t cpu);

/* Real mode, then long mode with the page tables that start_cpus() was told */
asm("    .globl start_begin, start_end, start_cr3, cpu_count\n"
    "    .balign 16\n"
    "    .code16\n"
    "start_begin:\n"
    "    cli\n"
    "    mov %cs, %ax\n"
    "    mov %ax, %ds\n"
    "    lgdtl start_gdtr - start_begin\n"
    "    mov $0x6b0, %eax\n"            /* PSE, PAE, PGE, SSE */
    "    mov %eax, %cr4\n"
    "    mov start_cr3 - start_begin, %eax\n"
    "    mov %eax, %cr3\n"
    "    mov $0xc0000080, %ecx\n"       /* EFER: SCE, LME, NXE */
    "    mov $0x901, %eax\n"
    "    xor %edx, %edx\n"
    "    wrmsr\n"
    "    mov $0x80010033, %eax\n"
    "    mov %eax, %cr0\n"
    "    ljmpl $8, $0x8000 + (start_64 - start_begin)\n"
    "    .balign 8\n"
    "start_gdt:\n"
    "    .quad 0, 0x00af9b000000ffff, 0x00cf93000000ffff\n"
    "start_gdtr:\n"
    "    .word 23\n"
    "    .long 0x8000 + (start_gdt - start_begin)\n"
    "    .balign 8\n"
    "start_cr3: .quad 0\n"
    "    .code64\n"
    "start_64:\n"
    "    mov $16, %eax\n"
    "    mov %eax, %ds\n"
    "    mov %eax, %es\n"
    "    mov %eax, %ss\n"
    "    movabs $start_high, %rax\n"
    "    movabs $0xffff800000000000, %rbx\n"
    "    add %rbx, %rax\n"
    "    jmp *%rax\n"
    "start_end:\n"
    "start_high:\n"
    "    mov $1, %edi\n"
    "    lock xadd %edi, cpu_count(%rip)\n"
    "    lea cpu_stacks + 8192(%rip), %rsp\n"
    "    mov %rdi, %rax\n"
    "    shl $13, %rax\n"
    "    add %rax, %rsp\n"
    "    call cpu_main\n"
    "    .data\n"
    "cpu_count: .long 1\n"
    "    .text\n");
extern const uint8_t start_begin[], start_end[], start_cr3[];

static inline void pause(void)
{
    asm volatile("pause" ::: "memory");
}

static inline int cpus_expected(void)
{
    uint32_t b, c;

    cpuid(1, &b, &c);
    b = b >> 16 & 0xff;
    return b ? b : 1;
}

static inline void delay(uint32_t loops)
{
    while (loops--) {
        pause();
    }
}

/*
 * Starts all others.  Each of them calls cpu_main() with a number from 1 on,
 * and has set none of its registers but those for long mode.  False if they are
 * not all there after some time.
 */
static inline bool start_cpus(uint64_t cr3)
{
    volatile uint32_t *apic = (volatile uint32_t *)APIC;

    *(uint64_t *)kernel(start_cr3) = cr3;
    for (int i = 0; i < start_end - start_begin; i++) {
        ((volatile uint8_t *)KERNEL)[START + i] =
            ((uint8_t *)kernel(start_begin))[i];
    }
    apic[0xf0 / 4] = 0x1ff;                     /* on */
    apic[0x300 / 4] = 0xc4500;                  /* INIT, to all others */
    delay(1000000);
    apic[0x300 / 4] = 0xc4600 | START >> 12;    /* SIPI */
    for (int i = 0; i < 100000 && cpus != cpus_expected(); i++) {
        delay(1000);
    }
    return cpus == cpus_expected();
}

#endif
