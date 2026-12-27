/*
 * What a segment register has is what was loaded into it
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * It does not change with the descriptor, and a load of the same selector gets
 * what the descriptor has now.  An operating system does both when it changes
 * from one process to another that has its own descriptors.
 */
#include "paging.h"

#define LOW             0xc0000000ULL   /* 32-bit code can access this */
#define CODE32          0x33
#define DATA            0x3b            /* the descriptor that changes */

enum { SEG_ES, SEG_DS, SEG_FS, SEG_GS };

static Table pd_low, pt_low;
static uint64_t descriptors[9];

extern const char ops32[], op32_es[], op32_ds[], op32_fs[], op32_gs[];

asm("    .balign 4096\n"
    "ops32:\n"
    "    .code32\n"
#define OP32(name, segment) \
    "    .balign 32\n" #name ": mov " segment ":0, %eax\n    int $0x80\n"
    OP32(op32_es, "%es")
    OP32(op32_ds, "%ds")
    OP32(op32_fs, "%fs")
    OP32(op32_gs, "%gs")
    "    .code64\n"
    "    .balign 4096\n");

/* Data of CPL 3, one page long */
static void set_descriptor(uint64_t base)
{
    *(volatile uint64_t *)kernel(&descriptors[DATA >> 3]) =
        0x0040f30000000fff | (base & 0xffffff) << 16 | (base >> 24) << 56;
}

static void load(int seg)
{
    switch (seg) {
    case SEG_ES:
        asm volatile("mov %0, %%es" :: "r" (DATA));
        break;
    case SEG_DS:
        asm volatile("mov %0, %%ds" :: "r" (DATA));
        break;
    case SEG_FS:
        asm volatile("mov %0, %%fs" :: "r" (DATA));
        break;
    default:
        asm volatile("mov %0, %%gs" :: "r" (DATA));
        break;
    }
}

/* What 32-bit code finds at the start of the segment */
static void check_segment(int seg, uint32_t expected, const char *what)
{
    static const char *const op[] = { op32_es, op32_ds, op32_fs, op32_gs };

    attempt_asm(LOW + (phys(op[seg]) - phys(ops32)), CODE32, USER_SS, 0, 0,
                LOW + 4096);
    check(result.vector == DONE && (uint32_t)result.rax == expected, what, 3,
          seg);
}

int main(void)
{
    struct {
        uint16_t limit;
        uint64_t base;
    } __attribute__((packed)) r;

    setup();
    KERNEL_HALF("add");
    for (int i = 0; i < 7; i++) {
        descriptors[i] = gdt[i];
    }
    descriptors[CODE32 >> 3] = 0x00cffb000000ffff;
    /* That of the TSS has two entries, and is not needed any more. */
    r.limit = sizeof(descriptors) - 1;
    r.base = (uint64_t)kernel(descriptors);
    asm volatile("lgdt %0" :: "m" (r));

    *(uint64_t *)kernel(&pml4[0][0]) |= U;
    *(uint64_t *)kernel(&pdpt_kernel[LOW >> 30]) = phys(pd_low) | P | W | U;
    *(uint64_t *)kernel(&pd_low[0]) = phys(pt_low) | P | W | U;
    *(uint64_t *)kernel(&pt_low[0]) = phys(ops32) | P | U;
    for (int i = 0; i < 2; i++) {
        *(uint64_t *)kernel(&pt_low[1 + i]) = phys(data[i]) | P | W | U;
        *(uint32_t *)kernel(data[i]) = 100 + i;
    }
    write_cr3(phys(pml4[0]));

    for (int seg = SEG_ES; seg <= SEG_GS; seg++) {
        for (int i = 0; i < 100; i++) {
            set_descriptor(LOW + 4096 + (i & 1) * 4096);
            load(seg);
            if (i & 2) {
                check_segment(seg, 100 + (i & 1), "segment");
            }
            if (i & 4) {
                /* This one is not loaded. */
                set_descriptor(LOW + 4096 + !(i & 1) * 4096);
                check_segment(seg, 100 + (i & 1), "changed descriptor");
            }
        }
        /* Flat again, for the code of the test */
        asm volatile("mov %0, %%es\n mov %0, %%ds" :: "r" (KERNEL_SS));
    }
    KERNEL_HALF("sub");
    ml_printf("%d failures\n", failures);
    return failures != 0;
}
