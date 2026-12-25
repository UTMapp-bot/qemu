/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * An SVE store must invalidate all the code it overwrites, not only what is
 * at the address of its first element.
 */

#include <stdint.h>
#include <minilib.h>

#define NOP 0xd503201fu
#define RET 0xd65f03c0u
#define MOVZ_W0(imm) (0x52800000u | ((imm) << 5))

/* Only .text is executable. */
asm(".pushsection .text\n"
    ".balign 4096\n"
    "code_page:\n"
    ".space 4096\n"
    ".popsection\n");
extern uint32_t code_page[];

/* As much as the longest vector, which replaces the code from word 2 on. */
static uint32_t new_code[64] = {
    NOP, NOP, MOVZ_W0(2), RET,
};

static void sync_code(void)
{
    for (int i = 0; i < 66; i++) {
        asm volatile("dc cvau, %0\n\t"
                     "dsb ish\n\t"
                     "ic ivau, %0\n\t"
                     "dsb ish\n\t"
                     "isb"
                     : : "r" (&code_page[i]) : "memory");
    }
}

int main(void)
{
    int (*fn)(void) = (int (*)(void))&code_page[4];
    int before, after;

    code_page[4] = MOVZ_W0(1);
    code_page[5] = RET;
    sync_code();
    before = fn();

    /* The function is 8 bytes into what is stored. */
    asm volatile("ptrue p0.b\n\t"
                 "ld1b {z0.b}, p0/z, [%0]\n\t"
                 "st1b {z0.b}, p0, [%1]"
                 : : "r" (new_code), "r" (&code_page[2])
                 : "z0", "p0", "memory");
    sync_code();
    after = fn();

    ml_printf("before: %d, after: %d\n", before, after);
    return before == 1 && after == 2 ? 0 : 1;
}
