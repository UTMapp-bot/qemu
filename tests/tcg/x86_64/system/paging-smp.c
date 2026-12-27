/*
 * Several vCPUs map, write and execute the same pages
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Each vCPU has its own page tables, and changes only these.  A write must be
 * seen by all, whatever the page was used for a moment ago, and code that was
 * written before somebody says so must be what runs after that.
 *
 * There are new pages for each round, as an accelerator may treat a page in
 * another way once this has happened often.
 */
#include "cpus.h"

#define ROUNDS          6000
#define STEPS           40
#define FRAMES          4               /* in a round */
#define SLOTS           16              /* addresses, for each vCPU */
#define ALIASES         1024            /* more addresses for one page */

#define FREE            0x2000000ULL    /* memory with nothing in it */
#define SLOTS_VA        (USER_HIGH + (100ULL << 21))
#define ALIASES_VA      (USER_HIGH + (110ULL << 21))

/* In a page: code, and a counter for each vCPU */
#define CODE            3               /* so that the number is aligned */
#define COUNTERS        1024

static Table root[MAX_CPUS], level3[MAX_CPUS], level2[MAX_CPUS];
static Table level1[MAX_CPUS], level1_aliases[MAX_CPUS][ALIASES / 512];
static uint32_t seed[MAX_CPUS];

static volatile int started, finished, failed;
static int waiting;
static volatile int round_now;
/* The last version of the code in each page that somebody has written */
static volatile uint32_t version[FRAMES];

static uint32_t rnd(int cpu, uint32_t n)
{
    return next_random(&seed[cpu], n);
}

static uint64_t frame_of(int round, int frame)
{
    return FREE + (round * FRAMES + frame) * 4096ULL;
}

static void fail(int cpu, const char *what, int frame, uint64_t v,
                 uint64_t expected)
{
    if (!__atomic_exchange_n(&failed, 1, __ATOMIC_SEQ_CST)) {
        ml_printf("FAIL %s: vCPU %d, round %d, page %d: 0x%lx, not 0x%lx\n",
                  what, cpu, round_now, frame, v, expected);
    }
}

static void map_slot(int cpu, int slot, uint64_t frame)
{
    uint64_t *pte = kernel(&level1[cpu][slot]), old = *pte;

    *pte = frame | P | W | (rnd(cpu, 2) ? A | D : 0) | (rnd(cpu, 2) ? G : 0);
    if (old & A) {
        invlpg(SLOTS_VA + slot * 4096);
    }
}

/* One vCPU writes the code of a page, and all can run it. */
static void change_code(int cpu, uint64_t va, int frame, uint32_t n)
{
    *(volatile uint32_t *)(va + CODE + 1) = (uint32_t)frame << 24 | n;
    asm volatile("" ::: "memory");
    version[frame] = n;
}

static void run_code(int cpu, uint64_t va, int frame)
{
    uint32_t at_least = version[frame], v, b, c;

    cpuid(0, &b, &c);                   /* serializes */
    asm volatile("call *%1" : "=a" (v) : "r" (va + CODE) : "memory");
    if (v >> 24 != frame || (v & 0xffffff) < at_least) {
        fail(cpu, "old code", frame, v, (uint32_t)frame << 24 | at_least);
    }
}

/* One page at more addresses than can be dealt with at a time */
static void use_aliases(int cpu, uint64_t frame)
{
    for (int i = 0; i < ALIASES; i++) {
        *(uint64_t *)kernel(&level1_aliases[cpu][i / 512][i % 512]) =
            frame | P | W | A | D;
    }
    for (int i = 0; i < ALIASES / 512; i++) {
        *(uint64_t *)kernel(&level2[cpu][110 + i]) =
            phys(level1_aliases[cpu][i]) | P | W | A;
    }
    for (int i = 0; i < ALIASES; i += 8) {
        *(volatile uint64_t *)(ALIASES_VA + i * 4096 + 2048 + 8 * cpu) = i;
    }
}

static void drop_aliases(int cpu)
{
    for (int i = 0; i < ALIASES / 512; i++) {
        *(uint64_t *)kernel(&level2[cpu][110 + i]) = 0;
    }
    write_cr3(phys(root[cpu]));
}

static void flush(int cpu)
{
    if (rnd(cpu, 2)) {
        write_cr3(phys(root[cpu]));
    } else {
        uint64_t cr4 = read_cr4();

        write_cr4(cr4 & ~CR4_PGE);
        write_cr4(cr4);
    }
}

static void do_round(int cpu, int round)
{
    uint64_t counter[FRAMES] = { 0 };
    uint32_t mine[FRAMES] = { 0 };
    int mapped[SLOTS];
    bool aliases = round % 16 == 0;

    if (aliases) {
        use_aliases(cpu, frame_of(round, 0));
    }
    for (int i = 0; i < SLOTS; i++) {
        mapped[i] = -1;
    }
    for (int i = 0; i < STEPS && !failed; i++) {
        int slot = rnd(cpu, SLOTS), op = rnd(cpu, 16), frame = mapped[slot];
        uint64_t va = SLOTS_VA + slot * 4096;

        if (op < 3 || frame < 0) {
            frame = mapped[slot] = rnd(cpu, FRAMES);
            map_slot(cpu, slot, frame_of(round, frame));
        } else if (op < 9) {
            volatile uint64_t *p = (volatile uint64_t *)(va + COUNTERS) + cpu;
            uint64_t v = *p;

            if (v != counter[frame]) {
                fail(cpu, "lost write", frame, v, counter[frame]);
            }
            *p = ++counter[frame];
        } else if (op < 11) {
            if (frame % cpus == cpu) {
                change_code(cpu, va, frame, ++mine[frame]);
            }
        } else if (op < 15) {
            run_code(cpu, va, frame);
        } else if (!rnd(cpu, 4)) {
            flush(cpu);
        }
    }
    if (aliases) {
        drop_aliases(cpu);
    }
}

/* All begin a round together. */
static void wait_for_others(int round)
{
    if (__atomic_add_fetch(&waiting, 1, __ATOMIC_SEQ_CST) == cpus) {
        waiting = 0;
        for (int i = 0; i < FRAMES; i++) {
            version[i] = 0;
        }
        __atomic_store_n(&round_now, round, __ATOMIC_SEQ_CST);
    } else {
        while (round_now != round && !failed) {
            pause();
        }
    }
}

static void work(int cpu)
{
    seed[cpu] = cpu * 77777 + 1;
    for (int i = 1; i <= ROUNDS && !failed; i++) {
        wait_for_others(i);
        do_round(cpu, i);
    }
    __atomic_fetch_add(&finished, 1, __ATOMIC_SEQ_CST);
}

void cpu_main(uint64_t cpu)
{
    if (cpu < MAX_CPUS) {
        write_cr3(phys(root[cpu]));
        __atomic_fetch_add(&cpus, 1, __ATOMIC_SEQ_CST);
        while (!started) {
            pause();
        }
        work(cpu);
    }
    for (;;) {
        asm volatile("cli; hlt");
    }
}

int main(void)
{
    static const uint8_t insns[] = { 0xb8, 0, 0, 0, 0, 0xc3 };

    setup();
    KERNEL_HALF("add");
    for (int i = 0; i < MAX_CPUS; i++) {
        uint64_t *l4 = kernel(root[i]);

        l4[0] = l4[256] = phys(pdpt_kernel) | P | W;
        l4[511] = phys(level3[i]) | P | W;
        *(uint64_t *)kernel(&level3[i][0]) = phys(level2[i]) | P | W;
        *(uint64_t *)kernel(&level2[i][100]) = phys(level1[i]) | P | W;
    }
    for (int i = 0; i < (ROUNDS + 1) * FRAMES; i++) {
        uint8_t *p = (uint8_t *)(KERNEL + FREE + i * 4096ULL) + CODE;

        for (int k = 0; k < sizeof(insns); k++) {
            p[k] = insns[k];
        }
        p[4] = i % FRAMES;
    }
    write_cr3(phys(root[0]));
    if (start_cpus(phys(root[0]))) {
        started = 1;
        work(0);
        while (finished < cpus) {
            pause();
        }
    } else {
        failed = 1;
    }
    write_cr3(phys(pml4[0]));
    KERNEL_HALF("sub");
    ml_printf("%d of %d vCPUs, %s\n", cpus, cpus_expected(),
              failed ? "failed" : "0 failures");
    return failed;
}
