/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A TLB that keeps the entries of an ASID while another one is in use: the
 * same address is mapped to a page of its own for each of a few ASIDs, more
 * than QEMU keeps the entries of. After every change of the ASID, a load, a
 * store and a call must go to the page of the current one; also after its page
 * table changed while another ASID was in use, and was invalidated from there
 * by address, by address for all ASIDs, by range, by ASID or as a whole; and
 * after code was written where another ASID runs it. A second code page is
 * mapped by a block, all of which an invalidation of any address in it is for.
 */

#include <stdint.h>
#include <stdbool.h>
#include <minilib.h>

#define PAGE 4096
#define NB_ASIDS 11

/* boot.S maps nothing here, so that this test can. */
#define VIRT 0x40600000ul
/*
 * The same for a block of 2 MiB. QEMU only knows one region that has all blocks
 * in it, the test's own too. This one is the last in the 16 MiB of that.
 */
#define VIRT_BLOCK 0x40e00000ul
#define BLOCK (1ul << 21)

/* Two sets of pages, for data and for code. */
static uint8_t data[2][NB_ASIDS][PAGE] __attribute__((aligned(PAGE)));
asm("    .text\n"
    "    .balign 4096\n"
    "code_pages:\n"
    "    .space 2 * 11 * 4096\n");
extern uint8_t code_pages[2][NB_ASIDS][PAGE];
asm("shared_page:\n"
    "    .space 4096\n");
extern uint8_t shared_page[PAGE];

static uint64_t l1[NB_ASIDS][512] __attribute__((aligned(PAGE)));
static uint64_t l2[NB_ASIDS][512] __attribute__((aligned(PAGE)));
static uint64_t l3[NB_ASIDS][512] __attribute__((aligned(PAGE)));

/* Which of the two sets each ASID has mapped now. */
static int set[NB_ASIDS];
static int errors, checks;

/* A page: accessed, not global, and executable at EL1. */
#define PTE(pa) ((uintptr_t)(pa) | 3 | 1 << 10 | 1 << 11)

static void barrier(void)
{
    asm volatile("dsb ish\n\tisb");
}

/* Whether TCR_EL1.A1 takes the ASID from TTBR1_EL1. */
static bool a1;

static void use(int i)
{
    uint64_t asid = (uint64_t)(i + 1) << 48;

    if (a1) {
        /* As Linux does it, by way of an ASID that has no user mappings. */
        asm volatile("msr ttbr1_el1, xzr\n\tisb\n\t"
                     "msr ttbr0_el1, %0\n\tisb\n\t"
                     "msr ttbr1_el1, %1\n\tisb"
                     : : "r"((uintptr_t)l1[i]), "r"(asid));
    } else {
        asm volatile("msr ttbr0_el1, %0\n\tisb"
                     : : "r"((uintptr_t)l1[i] | asid));
    }
}

static void write_code(int s, int i, uint32_t value)
{
    uint32_t *p = (uint32_t *)code_pages[s][i];

    p[0] = 0x52800000 | value << 5;             /* movz w0, #value */
    p[1] = 0xd65f03c0;                          /* ret */
    asm volatile("dc cvau, %0\n\tdsb ish\n\tic ialluis\n\tdsb ish\n\tisb"
                 : : "r"(p) : "memory");
}

/*
 * One ASID writes to the page that all have, while nothing has run there; then
 * another runs code there, which the first changes.
 */
static void check_shared(int i, int j)
{
    /* Volatile, as the page is also mapped elsewhere, here and below. */
    volatile uint32_t *p = (uint32_t *)(VIRT + 2 * PAGE);
    uint32_t (*fn)(void) = (uint32_t (*)(void))(VIRT + 2 * PAGE);

    for (uint32_t value = 0x100; value < 0x103; value++) {
        use(i);
        p[0] = 0x52800000 | value << 5;
        p[1] = 0xd65f03c0;
        p[2] = value;
        asm volatile("dc cvau, %0\n\tdsb ish\n\tic ivau, %0\n\tdsb ish\n\tisb"
                     : : "r"(p) : "memory");
        use(j);
        checks++;
        if (fn() != value && errors++ < 20) {
            ml_printf("asid %d runs what asid %d has replaced\n", j + 1, i + 1);
        }
    }
}

static uint32_t data_value(int s, int i)
{
    return 0x1000 * (s + 1) + i;
}

static void map(int i, int s)
{
    set[i] = s;
    l3[i][0] = PTE(data[s][i]);
    l3[i][1] = PTE(code_pages[s][i]);
    /* One that all have. */
    l3[i][2] = PTE(shared_page);
}

/*
 * Two pages of the block, in either half of it, have code of each set. Which
 * block is mapped at VIRT_BLOCK says which set: the test's own text, or the 2
 * MiB after its data, where block_code() puts it.
 */
static uint32_t *block_code(int s, int half)
{
    return (uint32_t *)(0x40a00000ul + s * BLOCK + half * BLOCK / 2);
}

static int block_set[NB_ASIDS];

static void map_block(int i, int s)
{
    block_set[i] = s;
    l2[i][VIRT_BLOCK >> 21 & 511] = (0x40a00000ul + s * BLOCK) | 1 | 1 << 10 |
                                    1 << 11;
}

static void check_block(int i, const char *when)
{
    /*
     * Use many pages, so that QEMU makes its TLB larger: if it is small, it
     * flushes all of it where more than one page is invalidated.
     */
    for (int page = 0; page < 512; page++) {
        *(volatile uint32_t *)(0x40200000ul + page * PAGE);
    }
    for (int half = 0; half < 2; half++) {
        uint32_t (*fn)(void) =
            (uint32_t (*)(void))(VIRT_BLOCK + half * BLOCK / 2);
        uint32_t code = fn(), want = 0x4000 + block_set[i] * 2 + half;

        checks++;
        if (code != want && errors++ < 20) {
            ml_printf("asid %d, %s: ran %x in a block, not %x\n", i + 1, when,
                      code, want);
        }
    }
}

/* Checks what the current ASID, i, has at the addresses. */
static void check(int i, const char *when)
{
    volatile uint32_t *p = (uint32_t *)VIRT;
    uint32_t (*fn)(void) = (uint32_t (*)(void))(VIRT + PAGE);
    uint32_t want = data_value(set[i], i), have = p[0], code = fn();

    checks++;
    if (have != want || code != want) {
        if (errors++ < 20) {
            ml_printf("asid %d, %s: read %x and ran %x, not %x\n", i + 1, when,
                      have, code, want);
        }
    }
    /* A store, which must go to that page too. */
    p[1] = checks;
    if (*(volatile uint32_t *)&data[set[i]][i][4] != checks) {
        if (errors++ < 20) {
            ml_printf("asid %d, %s: a store went elsewhere\n", i + 1, when);
        }
    }
}

/* Checks all, the first one first: that is the one most likely to be stale. */
static void check_all(int first, const char *when)
{
    use(first);
    check(first, when);
    /* Then in an order that reuses some soon and others late. */
    for (int n = 0; n < 3 * NB_ASIDS; n++) {
        int i = n % 3 == 2 ? first : (n - n / 3) % NB_ASIDS;

        use(i);
        check(i, when);
    }
}

typedef enum {
    BY_ADDRESS, BY_ADDRESS_ALL, BY_ASID, BY_RANGE, ALL, NB_WAYS,
} Way;

static void invalidate(Way way, int i, bool broadcast)
{
    uint64_t asid = (uint64_t)(i + 1) << 48;

    asm volatile("dsb ishst");
    for (int page = 0; page < 2; page++) {
        uint64_t va = (VIRT + page * PAGE) >> 12;

        switch (way) {
        case BY_ADDRESS:
            if (broadcast) {
                asm volatile("tlbi vae1is, %0" : : "r"(asid | va));
            } else {
                asm volatile("tlbi vae1, %0" : : "r"(asid | va));
            }
            break;
        case BY_ADDRESS_ALL:
            if (broadcast) {
                asm volatile("tlbi vaae1is, %0" : : "r"(va));
            } else {
                asm volatile("tlbi vaae1, %0" : : "r"(va));
            }
            break;
        case BY_ASID:
            if (broadcast) {
                asm volatile("tlbi aside1is, %0" : : "r"(asid));
            } else {
                asm volatile("tlbi aside1, %0" : : "r"(asid));
            }
            break;
        case BY_RANGE:
        {
            /* Of 4 KiB pages: 2 of them, from the first. */
            uint64_t range = asid | 1ull << 46 | (VIRT >> 12);

            if (broadcast) {
                asm volatile("sys #0, c8, c2, #1, %0" : : "r"(range));
            } else {
                asm volatile("sys #0, c8, c6, #1, %0" : : "r"(range));
            }
            break;
        }
        default:
            if (broadcast) {
                asm volatile("tlbi vmalle1is");
            } else {
                asm volatile("tlbi vmalle1");
            }
            break;
        }
    }
    barrier();
}

int main(void)
{
    static const char *const ways[] = {
        "after TLBI by address", "after TLBI by address for all ASIDs",
        "after TLBI by ASID", "after TLBI by range",
        "after TLBI of everything",
    };
    uint64_t ttbr, tcr, isar0, *boot_l1, *boot_l2;
    bool has_range;

    asm volatile("mrs %0, ttbr0_el1" : "=r"(ttbr));
    boot_l1 = (uint64_t *)ttbr;
    boot_l2 = (uint64_t *)(boot_l1[1] & 0xfffffffff000ull);
    asm volatile("mrs %0, id_aa64isar0_el1" : "=r"(isar0));
    has_range = isar0 >> 56 & 0xf & 2;
    /* ASIDs of 16 bits. */
    asm volatile("mrs %0, tcr_el1" : "=r"(tcr));
    tcr |= 1ull << 36;
    asm volatile("msr tcr_el1, %0\n\tisb" : : "r"(tcr));

    /* The blocks' code, through a mapping of boot.S's tables. */
    for (int s = 0; s < 2; s++) {
        boot_l2[(0x40a00000ul + s * BLOCK) >> 21 & 511] =
            (0x40a00000ul + s * BLOCK) | 1 | 1 << 10;
    }
    barrier();
    for (int n = 0; n < 4; n++) {
        uint32_t *p = block_code(n / 2, n % 2);

        p[0] = 0x52800000 | (0x4000 + n) << 5;
        p[1] = 0xd65f03c0;
        asm volatile("dc cvau, %0\n\tdsb ish\n\tic ialluis\n\tdsb ish\n\tisb"
                     : : "r"(p) : "memory");
    }

    for (int i = 0; i < NB_ASIDS; i++) {
        for (int e = 0; e < 512; e++) {
            l1[i][e] = boot_l1[e];
            l2[i][e] = boot_l2[e];
        }
        l1[i][1] = (uintptr_t)l2[i] | 3;
        l2[i][VIRT >> 21 & 511] = (uintptr_t)l3[i] | 3;
        for (int s = 0; s < 2; s++) {
            *(uint32_t *)data[s][i] = data_value(s, i);
            write_code(s, i, data_value(s, i));
        }
        map(i, 0);
        map_block(i, 0);
    }
    barrier();

    for (int round = 0; round < 160; round++) {
        Way way = round % NB_WAYS;
        int i = round * 4 % NB_ASIDS;

        if (round % 80 == 0) {
            a1 = round;
            asm volatile("msr tcr_el1, %0\n\tisb"
                         : : "r"(tcr | (uint64_t)a1 << 22));
            check_all(i, "at first");
        }
        if (way == BY_RANGE && !has_range) {
            continue;
        }
        use(i);
        check(i, "before a change");
        /* From another ASID, or the same. */
        use((i + round / 8) % NB_ASIDS);
        map(i, !set[i]);
        invalidate(way, i, round & 1);
        check_all(i, ways[way]);
    }

    for (int round = 0; round < 60; round++) {
        int i = round * 4 % NB_ASIDS;
        uint64_t asid = (uint64_t)(i + 1) << 48;
        uint64_t last = (VIRT_BLOCK + BLOCK - PAGE) >> 12;

        use(i);
        check_block(i, "before a change");
        use((i + round % 3) % NB_ASIDS);
        map_block(i, !block_set[i]);
        /*
         * An address in one half of the block is enough; also if it is the
         * last, and what follows it is invalidated too.
         */
        asm volatile("dsb ishst");
        if (round % 4 < 2) {
            asm volatile("tlbi vae1is, %0"
                         : : "r"(asid | (VIRT_BLOCK + 5 * PAGE) >> 12));
        } else if (round % 4 == 2 || !has_range) {
            asm volatile("tlbi vae1is, %0\n\ttlbi vae1is, %1"
                         : : "r"(asid | last), "r"(asid | (last + 1)));
        } else {
            asm volatile("sys #0, c8, c2, #1, %0"
                         : : "r"(asid | 1ull << 46 | last));
        }
        barrier();
        use(i);
        check_block(i, "after TLBI");
    }

    /*
     * The code of one ASID, already translated, changes: written at its
     * address in the test, and at its address in that ASID, whose entry in the
     * TLB is from before there was code in the page.
     */
    for (int round = 0; round < 20; round++) {
        int i = round * 3 % NB_ASIDS, s = set[i];
        uint32_t *p = (uint32_t *)code_pages[s][i];
        uint32_t (*fn)(void) = (uint32_t (*)(void))(VIRT + PAGE);
        uint32_t value = 0x3000 + round;

        use(i);
        fn();
        use((i + 1) % NB_ASIDS);
        check((i + 1) % NB_ASIDS, "before the code changes");
        if (round & 1) {
            write_code(s, i, value);
        } else {
            use(i);
            p = (uint32_t *)(VIRT + PAGE);
            p[0] = 0x52800000 | value << 5;
            asm volatile("dc cvau, %0\n\tdsb ish\n\tic ivau, %0\n\tdsb ish\n\t"
                         "isb" : : "r"(p) : "memory");
            use((i + 2) % NB_ASIDS);
        }
        use(i);
        checks++;
        if (fn() != value) {
            errors++;
            ml_printf("asid %d runs code that is no longer there\n", i + 1);
        }
        write_code(s, i, data_value(s, i));
        use((i + 3) % NB_ASIDS);
        use(i);
        check(i, "after the code changed");
    }

    for (int round = 0; round < 20; round++) {
        check_shared(round % NB_ASIDS, (round + 1 + round / 7) % NB_ASIDS);
    }

    asm volatile("msr ttbr1_el1, xzr\n\tmsr ttbr0_el1, %0\n\tisb"
                 : : "r"(ttbr));
    ml_printf("%d checks, %d errors\n", checks, errors);
    return errors != 0;
}
