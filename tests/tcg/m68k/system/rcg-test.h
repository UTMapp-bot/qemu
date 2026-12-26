/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * What the tests of RCG's gadgets for m68k share: running a few instructions
 * from a state, two pairs of pages that they can access and one for their code,
 * and the console.
 */

#ifndef RCG_TEST_H
#define RCG_TEST_H

#include "../../multiarch/system/rcg-common.h"
#include "minilib.h"
#include "rcg-low.h"

struct rcg_state {
    uint32_t reg[16];           /* %d0 to %d7, %a0 to %a7 */
    uint32_t sr, pc;
    uint32_t vector, fault, ssw;
};

_Static_assert(offsetof(struct rcg_state, sr) == RCG_SR &&
               offsetof(struct rcg_state, ssw) == RCG_SSW, "rcg-low.h");

extern struct rcg_state rcg_in, rcg_out;
void rcg_run(void);

/*
 * If set, what an access that faults and an instruction that was traced call:
 * whether to start the access again, or to go on.
 */
extern bool (*rcg_fixup)(void);

#define ARRAY_SIZE(x)   (sizeof(x) / sizeof((x)[0]))

#define VECTOR_ACCESS   (2 * 4)
#define VECTOR_DIVIDE   (5 * 4)
#define VECTOR_TRAP     (32 * 4)

#define SSW_READ        0x100

#define REG_A(N)        (8 + (N))
#define SR_USER         0x0700
#define SR_SUPER        0x2700
#define SR_TRACE        0x8000

/*
 * Two pairs of pages for the operands in memory, and one for code. Of each the
 * first is always mapped, and the second as the test says.
 */
#define PAGE            4096
#define RCG_EA(N)       (0x40000000 + (N) * 0x10000)

enum rcg_map { MAP_NONE, MAP_READ, MAP_WRITE };

struct rcg_state rcg_in, rcg_out;
bool (*rcg_fixup)(void);
uint8_t rcg_mem[3][2 * PAGE] __attribute__((aligned(PAGE)));

static uint32_t rcg_roots[128] __attribute__((aligned(512)));
static uint32_t rcg_pointers[128] __attribute__((aligned(512)));
static uint32_t rcg_pages[64] __attribute__((aligned(256)));

static void rcg_map(int pair, int page, enum rcg_map map)
{
    uint32_t pte = (uint32_t)&rcg_mem[pair][page * PAGE] |
                   (map == MAP_READ ? 4 : 0) | (map != MAP_NONE);

    rcg_pages[pair * 16 + page] = pte;
    asm volatile("pflusha" : : : "memory");
}

static void rcg_mmu_init(void)
{
    uint32_t root = (uint32_t)rcg_roots;

    rcg_roots[RCG_EA(0) >> 25] = (uint32_t)rcg_pointers | 3;
    rcg_pointers[RCG_EA(0) >> 18 & 127] = (uint32_t)rcg_pages | 3;
    for (int i = 0; i < 6; i++) {
        rcg_map(i >> 1, i & 1, MAP_WRITE);
    }
    asm volatile("movec %0, %%urp; movec %0, %%srp; movec %1, %%tc"
                 : : "d"(root), "d"(0x8000) : "memory");
}

/* The console and power of the virt machine */
void __sys_outc(char c)
{
    *(volatile uint32_t *)0xff008000 = (uint8_t)c;
}

void __attribute__((noreturn)) rcg_exit(int failed)
{
    *(volatile uint32_t *)0xff009004 = failed ? 3 : 2;
    for (;;) {
    }
}

int test_main(void);

/*
 * Clears the condition codes in rcg_out that no program can rely on. An
 * instruction whose store faults starts again, and TCG's ops may have changed
 * them by then. A division by 0 leaves all but X and C undefined, and QEMU
 * what was in their fields of env.
 */
static inline void rcg_mask_flags(void)
{
    if (rcg_out.vector == VECTOR_ACCESS && !(rcg_out.ssw & SSW_READ)) {
        rcg_out.sr &= ~0x1f;
    } else if (rcg_out.vector == VECTOR_DIVIDE) {
        rcg_out.sr &= ~0x0e;
    }
}

struct rcg_sum {
    uint32_t a, b;
};

static inline bool contains(const char *text, const char *part)
{
    for (; *text; text++) {
        int i = 0;

        while (part[i] && text[i] == part[i]) {
            i++;
        }
        if (!part[i]) {
            return true;
        }
    }
    return false;
}

/* A sum of the words that depends on their order, and is cheap */
static inline void rcg_add(struct rcg_sum *sum, const void *p, int size)
{
    const uint32_t *w = p;

    for (int i = 0; i < size / 4; i++) {
        sum->a += w[i];
        sum->a = sum->a << 5 | sum->a >> 27;
        sum->b ^= sum->a + i;
    }
}

#endif
