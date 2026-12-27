/*
 * What an operation costs must not depend on what the guest has done before
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Each of these is done for a while, and measured at the start and at the end.
 * The limits are far from what is normal, as the host may have other work.
 */
#include "paging.h"

#define BATCHES         8
#define LIMIT           8               /* times as long as at the start */

#define ALIASES         (1ULL << 40)    /* 1 GB of addresses */
#define PROCESSES       (2ULL << 40)    /* 512 GB */
#define FREE            0x4000000ULL    /* memory with nothing in it */
#define FREE_PAGES      4096

static Table pdpt_low, pd_aliases, pt_aliases, pd_processes, pt_processes[32];

static uint64_t rdtsc(void)
{
    uint32_t a, d;

    asm volatile("rdtsc" : "=a" (a), "=d" (d));
    return a | (uint64_t)d << 32;
}

/* For each of @count: the median, as an interrupt can come in between */
static uint64_t measure(void (*op)(uint32_t n), uint32_t from, uint32_t count)
{
    uint64_t sorted[BATCHES];

    for (int i = 0; i < BATCHES; i++) {
        uint64_t start = rdtsc(), time;
        int k = i;

        for (uint32_t n = 0; n < count; n++) {
            op(from + i * count + n);
        }
        time = rdtsc() - start;
        for (; k && sorted[k - 1] > time; k--) {
            sorted[k] = sorted[k - 1];
        }
        sorted[k] = time;
    }
    return sorted[BATCHES / 2] / count;
}

static void compare(const char *what, uint64_t first, uint64_t last)
{
    ml_printf("%s: %ld, then %ld\n", what, first, last);
    if (last > LIMIT * (first + 100)) {
        ml_printf("FAIL %s\n", what);
        failures++;
    }
}

static void repeat(const char *what, void (*op)(uint32_t n), uint32_t batch,
                   uint32_t total)
{
    uint64_t first;

    /* The first ones are not like the others. */
    measure(op, 1, batch);
    first = measure(op, 1 + BATCHES * batch, batch);
    for (uint32_t n = 1 + 2 * BATCHES * batch; n < total; n++) {
        op(n);
    }
    compare(what, first, measure(op, total, batch));
}

/* ---- A page that is mapped at many addresses ---- */

static uint64_t alias(uint32_t n)
{
    return ALIASES + n * 4096ULL;
}

static void alias_use(uint32_t n)
{
    *(volatile uint64_t *)alias(n) = n;
}

static void alias_flush(uint32_t n)
{
    invlpg(alias(n));
}

static void test_aliases(void)
{
    uint64_t few;

    for (int i = 0; i < 512; i++) {
        *(uint64_t *)kernel(&pt_aliases[i]) = phys(data[0]) | P | W | A | D;
        *(uint64_t *)kernel(&pd_aliases[i]) = phys(pt_aliases) | P | W | A;
    }
    for (int i = 0; i < 1024; i++) {
        alias_use(i);
    }
    /* Both times these are the oldest that there are. */
    measure(alias_flush, 0, 32);
    few = measure(alias_flush, 256, 32);
    for (int i = 1024; i < 512 * 512; i++) {
        alias_use(i);
    }
    compare("INVLPG of one mapping of many", few,
            measure(alias_flush, 512, 32));
}

/* ---- Programs that come and go ---- */

/* Page tables, pages and addresses are used again, in another combination. */
static void process(uint32_t n)
{
    static uint32_t next_table, next_page, seed = 1;
    uint64_t *upper[4], *table[4];

    for (int i = 0; i < 4; i++) {
        uint32_t slot = next_random(&seed, 128) * 4 + i;
        uint64_t va = PROCESSES + ((uint64_t)next_random(&seed, 512) << 30) +
                      ((uint64_t)slot << 21);

        table[i] = kernel(pt_processes[next_table++ % 32]);
        upper[i] = kernel(&pd_processes[slot]);
        *upper[i] = phys(table[i]) | P | W | A;
        for (int k = 0; k < 32; k++) {
            uint64_t page = FREE + (next_page++ % FREE_PAGES) * 4096;

            table[i][k] = page | P | W | A | D;
            *(volatile uint32_t *)(va + k * 4096) = n;
        }
    }
    for (int i = 0; i < 4; i++) {
        *upper[i] = 0;
        for (int k = 0; k < 32; k++) {
            table[i][k] = 0;
        }
    }
    write_cr3(phys(pml4[0]));
}

static void test_processes(void)
{
    for (int i = 0; i < 512; i++) {
        *(uint64_t *)kernel(&pdpt_low[i]) = phys(pd_processes) | P | W | A;
    }
    repeat("programs", process, 100, 40000);
}

/* ---- Code that changes ---- */

/*
 * At 0:  test %eax, %eax; jnz 64; ret
 * At 64: test %eax, %eax; 4 long NOPs; mov $n, %eax; ret
 *
 * The first part does not depend on any byte that changes.
 */
static const uint8_t code[] = {
    0x85, 0xc0, 0x75, 60, 0xc3, [64] =
    0x85, 0xc0, 0x0f, 0x1f, 0x80, 0, 0, 0, 0, 0x0f, 0x1f, 0x80, 0, 0, 0, 0,
    0x0f, 0x1f, 0x80, 0, 0, 0, 0, 0x0f, 0x1f, 0x80, 0, 0, 0, 0,
    0xb8, 0, 0, 0, 0, 0xc3
};
#define CODE_IMM        (sizeof(code) - 5)

static uint32_t call(const uint8_t *function)
{
    uint32_t v;

    asm volatile("call *%1" : "=a" (v) : "r" (function), "0" (1) : "memory");
    return v;
}

static void code_change(uint32_t n)
{
    uint8_t *page = kernel(data[1]);

    *(volatile uint32_t *)(page + CODE_IMM) = n;
    if (call(page) != n) {
        failures++;
    }
}

static void code_call(uint32_t n)
{
    call(kernel(data[1]));
}

static void test_code(void)
{
    uint64_t first;

    for (int i = 0; i < sizeof(code); i++) {
        *(uint8_t *)kernel(&data[1][i]) = code[i];
    }
    /* So often that what follows does not begin differently */
    measure(code_change, 1, 100);
    code_call(0);
    first = measure(code_call, 0, 1);
    repeat("code that changes", code_change, 100, 40000);
    code_call(0);
    compare("call of code that has changed", first, measure(code_call, 0, 1));
}

int main(void)
{
    setup();
    KERNEL_HALF("add");
    *(uint64_t *)kernel(&pml4[0][2]) = phys(pdpt_low) | P | W | A;
    *(uint64_t *)kernel(&pml4[0][4]) = phys(pdpt_low) | P | W | A;
    *(uint64_t *)kernel(&pdpt_low[0]) = phys(pd_aliases) | P | W | A;
    test_aliases();
    write_cr3(phys(pml4[0]));
    test_processes();
    test_code();
    KERNEL_HALF("sub");
    ml_printf("%d failures\n", failures);
    return failures != 0;
}
