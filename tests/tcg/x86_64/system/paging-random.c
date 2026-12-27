/*
 * Random changes of page tables, compared with a walk of them in software
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Changes entries of all levels that can map a page, in a few address spaces
 * and PCIDs, and after each does no more than the invalidation which the
 * architecture asks for: one of those that will do, or none if A was clear.
 * Then it reads, writes and executes, from CPL 0 and CPL 3, and compares the
 * result, the error code, and A and D with what the tables say.
 */
#include "paging.h"

#define ROUNDS          1000
#define STEPS           20000

#define SPACES          3
#define PCIDS           6               /* from 1 */
#define PRIVATE_TABLES  8

/*
 * Regions of 2 MB: two in each of three groups of 1 GB.  The first group is of
 * one address space, the second is in all, and the third can be a 1 GB page.
 */
enum { PRIVATE, SHARED, IN_1GB, GROUPS };
#define REGIONS         2
#define FIRST           32              /* the same for addresses and memory */
#define FRAMES          4               /* 2 MB each */
#define SLOTS           4               /* pages that are used in each region */

enum { READ, WRITE, EXECUTE };
enum { ONE_PAGE, ALL_PAGES, LARGE_PAGE };

static const int slots[SLOTS] = { 0, 5, 6, 511 };

static Table root[SPACES], level3[SPACES], level2[SPACES][GROUPS];
static Table level1_ops[SPACES], level1[PRIVATE_TABLES], level1_shared[REGIONS];
static bool in_use[PRIVATE_TABLES];

static bool has_1gb, has_invpcid, has_smep, pcide, smep, wp;
/* Mostly executes, and joins and splits pages without a change to the frames */
static bool joining, called, called_with_wp;
static uint64_t cr0, cr4;
static uint32_t seed, accesses, allowed;

/* Of each PCID; number 0 is for no PCIDs. */
static int space_of[PCIDS + 1], current;
static bool must_flush[PCIDS + 1];

static uint32_t rnd(uint32_t n)
{
    return next_random(&seed, n);
}

static uint64_t offset_of(int group, int region, int page)
{
    return ((uint64_t)group << 30) + ((uint64_t)(FIRST + region) << 21) +
           page * 4096;
}

static uint64_t frame_of(int frame, int slot)
{
    return ((uint64_t)(FIRST + frame) << 21) + slots[slot] * 4096;
}

static uint64_t *table_at(uint64_t entry)
{
    return (uint64_t *)(KERNEL + (entry & ADDR));
}

/* ---- Invalidation ---- */

static void switch_to(int pcid, bool keep)
{
    uint64_t cr3 = phys(root[space_of[pcid]]);

    current = pcid;
    if (pcide) {
        cr3 |= pcid | (keep && !must_flush[pcid] ? CR3_NOFLUSH : 0);
        must_flush[pcid] = false;
    }
    write_cr3(cr3);
}

static void flush_all(void)
{
    if (has_invpcid && rnd(2)) {
        invpcid(2, 0, 0);
    } else {
        write_cr4(cr4 & ~CR4_PGE);
        write_cr4(cr4);
    }
    for (int i = 1; i <= PCIDS; i++) {
        must_flush[i] = false;
    }
}

/* Calls @flush for the addresses that are needed to invalidate @what. */
static void for_pages(int group, int region, int what, int slot, int pcid,
                      void (*flush)(int pcid, uint64_t va))
{
    for (int high = 0; high < 2; high++) {
        uint64_t base = high ? USER_HIGH : USER;

        if (what == LARGE_PAGE) {
            /* Any address in it */
            flush(pcid, base + offset_of(group, region, rnd(512)));
            continue;
        }
        for (int i = 0; i < SLOTS; i++) {
            if (what == ALL_PAGES || i == slot) {
                flush(pcid, base + offset_of(group, region, slots[i]));
            }
        }
    }
}

static void flush_current(int pcid, uint64_t va)
{
    invlpg(va);
}

static void flush_other(int pcid, uint64_t va)
{
    invpcid(0, pcid, va);
}

/* @spaces: those that have the entry, as a mask */
static void invalidate(int group, int region, int what, int slot,
                       uint32_t spaces, bool global)
{
    int how = rnd(8);

    if (!how) {
        flush_all();
        return;
    }
    for (int i = 1; pcide && i <= PCIDS; i++) {
        if (i == current || !(spaces >> space_of[i] & 1)) {
            continue;
        }
        if (has_invpcid && !rnd(3)) {
            invpcid(1, i, 0);
            must_flush[i] = false;
        } else if (has_invpcid && !rnd(3)) {
            for_pages(group, region, what, slot, i, flush_other);
        } else {
            must_flush[i] = true;
        }
    }
    if (!(spaces >> space_of[current] & 1) && !global) {
        return;
    }
    if (!global && how == 1) {
        switch_to(current, false);
    } else if (!global && how == 2 && has_invpcid && pcide) {
        invpcid(1, current, 0);
    } else if (!global && how == 3 && has_invpcid) {
        invpcid(3, 0, 0);
    } else {
        for_pages(group, region, what, slot, current, flush_current);
    }
}

/* ---- Changes ---- */

static uint64_t rights(bool shared)
{
    return (rnd(8) ? P : 0) | (rnd(4) ? W : 0) | (rnd(4) ? U : 0) |
           (rnd(2) ? A : 0) | (rnd(2) ? D : 0) | (rnd(5) ? 0 : NX) |
           (shared && rnd(2) ? G : 0);
}

/* A processor only keeps entries with A. */
static bool may_be_cached(uint64_t old, uint64_t new)
{
    return (old & (P | A)) == (P | A) && old != new;
}

static uint64_t *pde_of(int space, int group, int region)
{
    return kernel(&level2[space][group][FIRST + region]);
}

static void change_page(void)
{
    int group = rnd(GROUPS), region = rnd(REGIONS), slot = rnd(SLOTS);
    int space = rnd(SPACES);
    uint64_t pde = *pde_of(space, group, region), *pte, old, new;

    if (!(pde & P) || (pde & PS)) {
        return;
    }
    pte = &table_at(pde)[slots[slot]];
    old = *pte;
    switch (rnd(5)) {
    case 0:
        new = old ^ W;
        break;
    case 1:
        new = old & ~(A | D);
        break;
    case 2:
        new = old & ~P;
        break;
    default:
        new = rnd(4) ? frame_of(region, slot) :
                       frame_of(rnd(FRAMES), rnd(SLOTS));
        new |= rights(group == SHARED);
        break;
    }
    *pte = new;
    if (may_be_cached(old, new)) {
        invalidate(group, region, ONE_PAGE, slot,
                   group == SHARED ? ~0u : 1u << space, old & G);
    }
}

/* A table for a region, with entries for the frames that a large page has */
static uint64_t new_table(int group, int region, uint64_t old, bool fill,
                          uint64_t flags)
{
    uint64_t table = 0;

    if (group == SHARED) {
        table = phys(level1_shared[region]);
        /* It stays the same table, and so nothing in it can change here. */
        fill &= !(old & P) || (old & PS);
    } else {
        for (int i = rnd(PRIVATE_TABLES), n = 0; n < PRIVATE_TABLES; n++) {
            if (!in_use[i]) {
                table = phys(level1[i]);
                break;
            }
            i = (i + 1) % PRIVATE_TABLES;
        }
    }
    for (int i = 0; table && fill && i < SLOTS; i++) {
        table_at(table)[slots[i]] = frame_of(region, i) | flags;
    }
    return table;
}

static void table_set_in_use(uint64_t entry, bool used)
{
    for (int i = 0; i < PRIVATE_TABLES; i++) {
        if ((entry & P) && !(entry & PS) &&
            (entry & ADDR) == phys(level1[i])) {
            in_use[i] = used;
        }
    }
}

static void change_region(void)
{
    int group = rnd(GROUPS), region = rnd(REGIONS), space = rnd(SPACES);
    bool shared = group == SHARED;
    uint64_t old = *pde_of(space, group, region), new = 0;

    /* Each address space has its own A and D. */
    for (int i = 0; shared && i < SPACES; i++) {
        old |= *pde_of(i, group, region) & (A | D);
    }
    if (joining && rnd(4)) {
        uint64_t flags = rnd(8) ? P | W | U | A | D : 0;

        if (rnd(2)) {
            new = frame_of(region, 0) | flags | PS;
        } else {
            new = new_table(group, region, old, true, flags);
            new |= new ? P | W | U | A : 0;
        }
    } else {
        switch (rnd(5)) {
        case 0:
            new = old ^ W;
            break;
        case 1:
            new = old ^ U;
            break;
        case 2:
            new = old & ~(A | (old & PS ? D : 0));
            break;
        case 3:
            new = frame_of(rnd(4) ? region : rnd(FRAMES), 0) | rights(shared) |
                  PS;
            break;
        case 4:
            new = new_table(group, region, old, rnd(2), rights(shared));
            new |= new ? (rights(false) & ~D) | P : 0;
            break;
        }
    }
    if (!(new & P)) {
        new = 0;
    }
    if (!shared) {
        table_set_in_use(old, false);
        table_set_in_use(new, true);
    }
    for (int i = 0; i < SPACES; i++) {
        if (shared || i == space) {
            *pde_of(i, group, region) = new;
        }
    }
    if (may_be_cached(old, new)) {
        /* What is below can be global. */
        invalidate(group, region, old & PS ? LARGE_PAGE : ALL_PAGES, 0,
                   shared ? ~0u : 1u << space, shared);
    }
}

static void change_1gb(void)
{
    int space = rnd(SPACES);
    uint64_t *entry = kernel(&level3[space][IN_1GB]), old = *entry, new;

    if (!has_1gb) {
        return;
    }
    switch (rnd(4)) {
    case 0:
        new = rights(false) | PS;
        break;
    case 1:
        new = old ^ W;
        break;
    default:
        new = phys(level2[space][IN_1GB]) | (rights(false) & ~D) | P;
        break;
    }
    if (!(new & P)) {
        new = 0;
    }
    *entry = new;
    if (!may_be_cached(old, new)) {
        return;
    }
    if (old & PS) {
        invalidate(IN_1GB, rnd(REGIONS), LARGE_PAGE, 0, 1u << space, false);
    } else {
        for (int i = 0; i < REGIONS; i++) {
            invalidate(IN_1GB, i, ALL_PAGES, 0, 1u << space, false);
        }
    }
}

/* In a page: code, a value to read, one to write, and code that calls */
#define CALLER          64

static void set_content(uint64_t gpa, uint32_t id)
{
    /* mov %rsi, %cr0; call *%rdi */
    static const uint8_t caller[] = { 0x0f, 0x22, 0xc6, 0xff, 0xd7 };
    volatile uint8_t *p = (volatile uint8_t *)(KERNEL + gpa);

    write_code(gpa, id);
    *(volatile uint64_t *)(p + 8) = id + 0x100000;
    for (int i = 0; i < sizeof(caller); i++) {
        p[CALLER + i] = caller[i];
    }
    write_code(gpa + CALLER + sizeof(caller), id);
}

/* ---- Accesses ---- */

typedef struct {
    bool ok;
    uint64_t error, gpa;
    uint64_t *entry[4];
    int count;
} Walk;

static Walk walk(uint64_t va, int cpl, int kind)
{
    Walk w = { .error = (cpl ? E_U : 0) | (kind == WRITE ? E_W : 0) |
                        (kind == EXECUTE ? E_I : 0) };
    uint64_t *table = kernel(root[space_of[current]]), all = W | U, nx = 0;

    for (int level = 3;; level--) {
        uint64_t *e = &table[va >> (12 + 9 * level) & 511];

        w.entry[w.count++] = e;
        if (!(*e & P)) {
            return w;
        }
        all &= *e;
        nx |= *e & NX;
        if (!level || (*e & PS)) {
            uint64_t mask = (1ULL << (12 + 9 * level)) - 1;

            w.error |= E_P;
            w.gpa = (*e & ADDR & ~mask) | (va & mask);
            w.ok = !(cpl && !(all & U)) &&
                   !(kind == WRITE && !(all & W) && (cpl || wp)) &&
                   !(kind == EXECUTE && (nx || (!cpl && (all & U) && smep)));
            return w;
        }
        table = table_at(*e);
    }
}

static bool result_is_right(const Walk *w, int group, int kind, uint64_t value)
{
    const uint8_t *p = (const uint8_t *)(KERNEL + w->gpa);

    if (!w->ok) {
        return result.vector == PF && result.error == w->error;
    }
    if (result.vector != DONE) {
        return false;
    }
    for (int i = 0; i < w->count; i++) {
        /* A group that is shared has other upper entries in each space. */
        if (!(*w->entry[i] & A) && (group != SHARED || i == 3)) {
            return false;
        }
    }
    switch (kind) {
    case READ:
        return result.rax == *(const uint64_t *)(p + 8);
    case WRITE:
        return *(const uint64_t *)(p + 16) == value &&
               ((*w->entry[w->count - 1] & D) ||
                (group == SHARED && w->count < 4));
    default:
        return result.rax == *(const uint32_t *)(p + 1);
    }
}

static void access_page(void)
{
    static const char *const op[] = { op_read, op_write, op_exec };
    static const char *const names[] = { "read", "write", "execute" };
    int group = rnd(GROUPS), region = rnd(REGIONS), slot = rnd(SLOTS);
    int kind = joining && rnd(3) ? EXECUTE : rnd(3), cpl = rnd(2) ? 3 : 0;
    uint64_t va = (rnd(2) ? USER_HIGH : USER) +
                  offset_of(group, region, slots[slot]);
    uint64_t value = rnd(1 << 20);
    Walk w = walk(va, cpl, kind);

    accesses++;
    allowed += w.ok;
    /* An old entry with fewer rights can lead to a fault, but only one. */
    for (int tries = 0; tries < 2; tries++) {
        attempt(op[kind], cpl, va + (kind == READ ? 8 : kind == WRITE ? 16 : 0),
                value);
        if (result_is_right(&w, group, kind, value)) {
            return;
        }
        if (!w.ok || result.vector != PF) {
            break;
        }
    }
    check(false, names[kind], cpl, va);
}

/* What the code in a page calls */
static void change_from_page(void)
{
    called = true;
    if (called_with_wp != wp) {
        wp = called_with_wp;
        cr0 ^= CR0_WP;
        flush_all();
    }
    switch (rnd(4)) {
    case 0:
        change_page();
        break;
    case 1:
        change_1gb();
        break;
    default:
        change_region();
        break;
    }
}

/*
 * Code writes CR0.WP and calls a function that changes the tables, mostly those
 * for some other page, but also for its own.  Then it is gone, or other code.
 */
static void call_from_page(void)
{
    static uint8_t stack[4096] __attribute__((aligned(16)));
    int group = rnd(GROUPS), region = rnd(REGIONS), slot = rnd(SLOTS);
    uint64_t va = (rnd(2) ? USER_HIGH : USER) +
                  offset_of(group, region, slots[slot]);
    Walk w = walk(va, 0, EXECUTE);

    if (!w.ok) {
        return;
    }
    accesses++;
    called_with_wp = rnd(2);
    called = false;
    /* The first one can fault because of an old entry, as in access_page(). */
    for (int tries = 0; tries < 2 && !called; tries++) {
        attempt_asm(va + CALLER, KERNEL_CS, KERNEL_SS,
                    (uint64_t)kernel(change_from_page),
                    called_with_wp ? cr0 | CR0_WP : cr0 & ~CR0_WP,
                    (uint64_t)kernel(stack + sizeof(stack)));
    }
    w = walk(va, 0, EXECUTE);
    allowed += w.ok;
    if (w.ok ? result.vector != DONE ||
               result.rax != *(volatile uint32_t *)(KERNEL + w.gpa + 1) :
               result.vector != PF || result.error != w.error) {
        check(false, "return to a page", 0, va);
    }
}

/* ---- Rounds ---- */

static void start(uint32_t round)
{
    seed = round * 7919;
    joining = round & 1;
    pcide = false;
    smep = false;
    wp = true;
    write_cr3(phys(pml4[0]));
    cr0 = read_cr0() | CR0_WP;
    write_cr0(cr0);
    cr4 = read_cr4() & ~(CR4_PCIDE | CR4_SMEP);
    write_cr4(cr4 & ~CR4_PGE);
    write_cr4(cr4);

    for (int i = 0; i < 512; i++) {
        for (int k = 0; k < PRIVATE_TABLES; k++) {
            *(uint64_t *)kernel(&level1[k][i]) = 0;
        }
        for (int k = 0; k < REGIONS; k++) {
            *(uint64_t *)kernel(&level1_shared[k][i]) = 0;
        }
    }
    for (int i = 0; i < PRIVATE_TABLES; i++) {
        in_use[i] = false;
    }
    for (int i = 0; i < FRAMES * SLOTS; i++) {
        set_content(frame_of(i / SLOTS, i % SLOTS), i + 1);
    }
    for (int i = 0; i < SPACES; i++) {
        uint64_t *l4 = kernel(root[i]), *l3 = kernel(level3[i]);

        l4[0] = l4[256] = phys(pdpt_kernel) | P | W;
        l4[1] = l4[511] = phys(level3[i]) | P | W | U;
        for (int k = 0; k < GROUPS; k++) {
            l3[k] = phys(level2[i][k]) | P | W | U;
            for (int n = 0; n < REGIONS; n++) {
                *pde_of(i, k, n) = 0;
            }
        }
        *(uint64_t *)kernel(&level2[i][0][0]) = phys(level1_ops[i]) | P | W | U;
        *(uint64_t *)kernel(&level1_ops[i][511]) = phys(ops) | P | U;
    }
    for (int i = 1; i <= PCIDS; i++) {
        space_of[i] = rnd(SPACES);
        must_flush[i] = true;
    }
}

static void step(uint32_t n)
{
    int pcid = rnd(PCIDS) + 1;

    switch (rnd(24)) {
    case 0 ... 2:
        change_page();
        break;
    case 3 ... 4:
        change_region();
        break;
    case 5:
        change_1gb();
        break;
    case 6 ... 7:
        if (!joining || !rnd(6)) {
            switch_to(pcid, rnd(4));
        }
        break;
    case 8:
        if (pcid != current && !rnd(4)) {
            space_of[pcid] = rnd(SPACES);
            must_flush[pcid] = true;
        }
        break;
    case 9:
        if (!rnd(6)) {
            wp = !wp;
            cr0 ^= CR0_WP;
            write_cr0(cr0);
            flush_all();
        }
        break;
    case 10:
        if (has_smep && !rnd(6)) {
            smep = !smep;
            cr4 ^= CR4_SMEP;
            write_cr4(cr4);
            flush_all();
        }
        break;
    case 11:
        set_content(frame_of(rnd(FRAMES), rnd(SLOTS)), 0x1000 + n);
        break;
    case 12:
        call_from_page();
        break;
    default:
        access_page();
        break;
    }
}

int main(void)
{
    uint32_t b, c;
    bool has_pcid;

    setup();
    KERNEL_HALF("add");
    cpuid(1, &b, &c);
    has_pcid = c & 1 << 17;
    cpuid(7, &b, &c);
    has_smep = b & 1 << 7;
    has_invpcid = b & 1 << 10;
    has_1gb = cpuid_edx(0x80000001) & 1 << 26;

    for (uint32_t i = 1; i <= ROUNDS && !failures; i++) {
        start(i);
        if (has_pcid && (i & 2)) {
            cr4 |= CR4_PCIDE;
            write_cr4(cr4);
            pcide = true;
        }
        switch_to(1, false);
        for (uint32_t k = 0; k < STEPS && !failures; k++) {
            step(k);
        }
        if (failures) {
            ml_printf("round %d\n", (int)i);
        }
    }
    write_cr3(phys(pml4[0]));
    write_cr4(cr4 & ~(CR4_PCIDE | CR4_SMEP));
    KERNEL_HALF("sub");
    ml_printf("%d accesses, %d allowed, %d failures\n", (int)accesses,
              (int)allowed, failures);
    return failures != 0;
}
