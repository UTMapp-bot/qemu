/*
 * Memory of a VGA card that comes and goes while it is written to
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * An accelerator may give the guest this memory directly, and watch it for the
 * display.  One vCPU turns the BAR off and on again as a driver does when it
 * starts, and the others write.
 */
#include "cpus.h"

#define ROUNDS          300
#define SIZE            (16 << 20)

static volatile bool started, stop, atomic;
static volatile uint64_t *memory;
/* Without and with atomic accesses */
static volatile uint32_t writes[2][MAX_CPUS];

static uint32_t pci_read(uint32_t device, uint32_t offset)
{
    uint32_t v;

    asm volatile("outl %0, %1" :: "a" (0x80000000 | device << 11 | offset),
                 "Nd" ((uint16_t)0xcf8));
    asm volatile("inl %1, %0" : "=a" (v) : "Nd" ((uint16_t)0xcfc));
    return v;
}

static void pci_write(uint32_t device, uint32_t offset, uint32_t v)
{
    asm volatile("outl %0, %1" :: "a" (0x80000000 | device << 11 | offset),
                 "Nd" ((uint16_t)0xcf8));
    asm volatile("outl %0, %1" :: "a" (v), "Nd" ((uint16_t)0xcfc));
}

void cpu_main(uint64_t cpu)
{
    __atomic_fetch_add(&cpus, 1, __ATOMIC_SEQ_CST);
    while (!started) {
        pause();
    }
    for (uint32_t i = cpu; !stop && cpu < MAX_CPUS; i += 61) {
        volatile uint64_t *p = &memory[i % (SIZE / 8)];
        uint64_t v = i;
        bool now = atomic;

        /* What is atomic is another path if this is not RAM at the moment. */
        switch (now ? cpu % 3 : 3) {
        case 0:
            asm volatile("lock xaddq %0, %1" : "+r" (v), "+m" (*p));
            break;
        case 1:
            asm volatile("lock orq $5, %0" : "+m" (*p));
            break;
        case 2:
            asm volatile("xchgb %b0, %1" :
                         "+q" (v), "+m" (*(volatile uint8_t *)p));
            break;
        default:
            *p = v;
            break;
        }
        writes[now][cpu]++;
    }
    for (;;) {
        asm volatile("cli; hlt");
    }
}

int main(void)
{
    uint32_t device, command, bar;
    bool ok;

    setup();
    KERNEL_HALF("add");
    for (device = 0; device < 32; device++) {
        if (pci_read(device, 8) >> 16 == 0x0300) {
            break;
        }
    }
    if (device == 32) {
        KERNEL_HALF("sub");
        ml_printf("no VGA card\n");
        return 1;
    }
    bar = pci_read(device, 0x10) & ~15u;
    command = pci_read(device, 4) & 0xffff;
    memory = (volatile uint64_t *)(KERNEL + bar);
    ok = start_cpus(phys(pml4[0]));
    started = true;
    for (int i = 0; i < 2 * ROUNDS; i++) {
        atomic = i >= ROUNDS;
        pci_write(device, 4, command & ~2u);
        pci_write(device, 4, command | 2);
        delay(i % 64 * 16);
    }
    stop = true;
    delay(10000);
    memory[0] = 0x123456789abcdef;
    ok &= memory[0] == 0x123456789abcdef;
    for (int i = 1; i < cpus; i++) {
        ok &= writes[0][i] && writes[1][i];
    }
    KERNEL_HALF("sub");
    ml_printf("%d of %d vCPUs, %s\n", cpus, cpus_expected(),
              ok ? "0 failures" : "failed");
    return !ok;
}
