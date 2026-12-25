/*
 * Test MWAIT with the hint that masked interrupts end the wait
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * CPUID leaf 5 announces the hint, therefore MWAIT must accept it. Interrupts
 * are disabled here and none is pending, but MWAIT may end for any reason.
 */
#include <stdint.h>
#include <minilib.h>

int main(void)
{
    uint32_t eax = 5, ebx, ecx = 0, edx;
    uint64_t line = 0;

    asm volatile ("cpuid" : "+a" (eax), "=b" (ebx), "+c" (ecx), "=d" (edx));
    ml_printf("CPUID.5:ECX = %x\n", ecx);
    if (!(ecx & 2)) {
        ml_printf("SKIP: no support for the hint\n");
        return 0;
    }

    /* A general protection fault would reset the machine */
    asm volatile ("monitor" : : "a" (&line), "c" (0), "d" (0));
    asm volatile ("mwait" : : "a" (0), "c" (1));
    ml_printf("PASS\n");
    return 0;
}
