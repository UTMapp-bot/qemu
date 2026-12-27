/*
 * What page tables, privilege levels and canonical addresses allow
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The kernel of this test runs in the upper half of the address space, as that
 * of an operating system does.  It tries each kind of access, from CPL 0 and
 * from CPL 3, and compares the exception with what the architecture prescribes.
 */
#include "paging.h"

#define FREE            0x4000000ULL    /* 2 MB of memory with nothing in it */

static Table pt_rights, pt_moving, pt_small, pd_small;

/* ---- Tests ---- */

/* Every combination of rights in two levels, with each access */
static void test_rights(bool smep)
{
    static const char *const names[] = { "read", "write", "execute" };
    static const char *const op[] = { op_read, op_write, op_exec };
    uint64_t *pte = kernel(&pt_rights[0]), *pde = kernel(&pd[0][2]);
    uint8_t *page = kernel(data[0]);
    uint64_t cr0 = read_cr0();

    page[0] = 0xcd;                             /* int $0x80 */
    page[1] = 0x80;
    for (int n = 0; n < 1 << 11; n++) {
        bool wp = n & 1, user = n & 2, high = n & 4;
        uint64_t flags = (n & 8 ? P : 0) | (n & 16 ? W : 0) | (n & 32 ? U : 0) |
                         (n & 64 ? NX : 0);
        uint64_t upper = (n & 128 ? W : 0) | (n & 256 ? U : 0) |
                         (n & 512 ? NX : 0);
        uint64_t va = (high ? USER_HIGH : USER) + 0x400000;
        uint64_t all = flags & (upper | P);
        bool noexec = (flags | upper) & NX, both = n & 1024;

        /* With 1024 the entry changes from one that allows all. */
        write_cr0(wp ? cr0 | CR0_WP : cr0 & ~CR0_WP);
        for (int kind = 0; kind < 3; kind++) {
            uint64_t error = (user ? E_U : 0) | (kind == 1 ? E_W : 0) |
                             (kind == 2 ? E_I : 0) | (flags & P ? E_P : 0);
            bool ok = (flags & P) && (!user || (all & U));
            uint64_t after;

            if (kind == 1 && !(all & W) && (user || wp)) {
                ok = false;
            }
            if (kind == 2 && (noexec || (!user && smep && (all & U)))) {
                ok = false;
            }
            if (both) {
                *pde = phys(pt_rights) | P | W | U;
                *pte = phys(data[0]) | P | W | U;
                invlpg(va);
                attempt(op_write, 0, va + 8, 1);
                attempt(op_read, user ? 3 : 0, va, 0);
            }
            *pde = phys(pt_rights) | P | upper;
            *pte = phys(data[0]) | flags;
            invlpg(va);
            attempt(op[kind], user ? 3 : 0, kind == 1 ? va + 8 : va, n);
            after = *pte;
            if (ok) {
                check(result.vector == DONE, names[kind], user ? 3 : 0, n);
                check((after & A) && !(after & D) == (kind != 1), "A and D",
                      user ? 3 : 0, n);
                check(kind != 1 || *(uint64_t *)(page + 8) == n, "written data",
                      user ? 3 : 0, n);
            } else {
                check(result.vector == PF && result.error == error &&
                      result.cr2 == (kind == 1 ? va + 8 : va), names[kind],
                      user ? 3 : 0, n);
                check(!(after & D), "D", user ? 3 : 0, n);
            }
        }
    }
    write_cr0(cr0);
}

static void test_reserved(void)
{
    map(0, 0, phys(data[0]) | P | W | U | RESERVED);
    for (int cpl = 0; cpl <= 3; cpl += 3) {
        attempt(op_read, cpl, USER, 0);
        check(result.vector == PF &&
              /* P is always set by a processor, but not by TCG. */
              (result.error & ~E_P) == (E_RSVD | (cpl ? E_U : 0)),
              "reserved bit", cpl, 0);
    }
}

/* Nothing of the kernel is there for CPL 3, however it asks. */
static void test_kernel_memory(void)
{
    static const uint64_t va[] = {
        KERNEL, KERNEL + 0x100000, USER_HIGH + 2 * 4096,
    };
    static const char *const op[] = {
        op_read, op_write, op_add, op_exec, op_pop, op_push, op_read_rbp,
        op_read_sse, op_write_sse, op_copy, op_store,
    };

    map(0, 1, phys(data[1]) | P | W | U);
    map(0, 2, phys(data[2]) | P | W);
    invlpg(USER_HIGH + 2 * 4096);
    for (int i = 0; i < 3; i++) {
        for (int k = 0; k < sizeof(op) / sizeof(op[0]); k++) {
            /* So that the kernel has used it just before */
            attempt(op_read, 0, va[i] + 64, 0);
            check(result.vector == DONE, "read of the kernel", 0, va[i]);
            attempt(op[k], 3, va[i] + 64, USER + 4096);
            check(result.vector == PF && (result.error & ~(E_W | E_I)) ==
                  (E_P | E_U), "access to the kernel's memory", 3,
                  va[i] + k);
        }
    }
    /* An atomic access is a write, also if there is nothing to read. */
    map(0, 1, 0);
    attempt(op_add, 3, USER + 4096, 0);
    check(result.vector == PF && result.error == (E_U | E_W), "atomic access",
          3, 0);
}

static void test_canonical(void)
{
    static const uint64_t va[] = {
        0x0000800000000010, 0xffff7ffffffffff0, 0x0100008000000000,
        0x8000008000000000, 0xfeff800000100000, 0x7fff800000100000,
        0x0001000000000000,
    };

    map(0, 0, phys(data[0]) | P | W | U);
    for (int cpl = 0; cpl <= 3; cpl += 3) {
        for (int i = 0; i < sizeof(va) / sizeof(va[0]); i++) {
            static const char *const op[] = {
                op_read, op_write, op_add, op_exec, op_read_sse, op_write_sse,
                op_store,
                /* #SS on a processor, and #GP with TCG */
                op_pop, op_push, op_read_rbp,
            };

            for (int k = 0; k < sizeof(op) / sizeof(op[0]); k++) {
                attempt(op[k], cpl, va[i], 0);
                check((result.vector == GP || (k >= 7 && result.vector == SS))
                      && !result.error, "not canonical", cpl, va[i] + k);
            }
        }
        /* The last bytes of the lower half are at a canonical address. */
        attempt(op_read, cpl, 0x00007ffffffffff8, 0);
        check(result.vector == PF && result.cr2 == 0x00007ffffffffff8 &&
              result.error == (cpl ? E_U : 0), "canonical", cpl, 0);
    }
}

/* An access that begins in a page which allows it */
static void test_two_pages(void)
{
    uint8_t *page = kernel(data[1]);

    map(0, 1, phys(data[1]) | P | W | U);
    for (int cpl = 0; cpl <= 3; cpl += 3) {
        uint64_t user = cpl ? E_U : 0;

        for (int i = 0; i < 4096; i++) {
            page[i] = i;
        }
        map(0, 2, phys(data[2]) | P | (cpl ? W : U));
        attempt(op_write, cpl, USER + 2 * 4096 - 3, ~0ULL);
        check(result.vector == PF && result.cr2 == USER + 2 * 4096 &&
              result.error == (E_P | E_W | user), "write to two pages", cpl, 0);
        check(page[4093] == 0xfd && page[4095] == 0xff, "first page", cpl, 0);
        attempt(op_write_sse, cpl, USER + 2 * 4096 - 3, 0);
        check(result.vector == PF && result.cr2 == USER + 2 * 4096 &&
              page[4094] == 0xfe, "SSE write to two pages", cpl, 0);

        /* String instructions have done what they could. */
        attempt(op_store, cpl, USER + 2 * 4096 - 5, 0x55);
        check(result.vector == PF && result.cr2 == USER + 2 * 4096 &&
              result.rcx == 11 && result.rdi == USER + 2 * 4096 &&
              page[4090] == 0xfa && page[4091] == 0x55 && page[4095] == 0x55,
              "REP STOS", cpl, 0);
        map(0, 2, phys(data[2]));
        attempt(op_copy, cpl, USER + 4096, USER + 2 * 4096 - 7);
        check(result.vector == PF && result.cr2 == USER + 2 * 4096 &&
              result.error == user && result.rcx == 9 &&
              result.rsi == USER + 2 * 4096 && result.rdi == USER + 4096 + 7 &&
              page[6] == 0x55, "REP MOVS", cpl, 0);
    }
}

/* Large pages, and one page that is split */
static void test_large(void)
{
    uint64_t *pde = kernel(&pd[0][1]);
    uint64_t va = USER + 0x200000, page = 0x400000;

    *(uint64_t *)(KERNEL + page + 0x5008) = 0x1234;
    for (int i = 0; i < 16; i++) {
        uint64_t flags = (i & 1 ? W : 0) | (i & 2 ? U : 0) | (i & 4 ? NX : 0);
        int cpl = i & 8 ? 3 : 0;

        *pde = page | flags | P | PS;
        invlpg(va);
        attempt(op_read, cpl, va + 0x5008, 0);
        if (cpl && !(flags & U)) {
            check(result.vector == PF && result.error == (E_P | E_U),
                  "large page, read", cpl, i);
        } else {
            check(result.vector == DONE && result.rax == 0x1234,
                  "large page, read", cpl, i);
            check((*pde & (A | D)) == A, "large page, A", cpl, i);
        }
        attempt(op_write, cpl, va + 0x5008, 0x1234);
        check((cpl && !(flags & U)) || !(flags & W) ?
              result.vector == PF : result.vector == DONE && (*pde & D),
              "large page, write", cpl, i);
    }
}

/* INVLPG for any address in a page is for all of the page. */
static void test_large_flush(uint64_t *entry, uint64_t va, uint64_t page)
{
    uint64_t code = va + (phys(op_ud) - page);

    for (int cpl = 0; cpl <= 3; cpl += 3) {
        *entry = page | P | W | U | PS;
        invlpg(va);
        attempt(op_read, cpl, code, 0);
        check(result.vector == DONE, "large page", cpl, page);
        attempt(op_exec, cpl, code, 0);
        check(result.vector == UD, "code in a large page", cpl, page);
        *entry = 0;
        invlpg(va);
        attempt(op_read, cpl, code, 0);
        check(result.vector == PF, "large page, gone", cpl, page);
        attempt(op_exec, cpl, code, 0);
        check(result.vector == PF, "code in a large page, gone", cpl, page);
    }
}

static void check_code(const char *what, int cpl, uint64_t va, int n)
{
    attempt(op_exec, cpl, va, 0);
    if (n) {
        check(result.vector == DONE && result.rax == n, what, cpl, va);
    } else {
        check(result.vector == PF, what, cpl, va);
    }
}

/*
 * The guest makes one large page of smaller ones, in the same frames.  From
 * then on INVLPG for any address in it is for all of it, also for code which
 * ran before.
 *
 * @entry: for the large page, @small: what it is before that
 */
static void test_joined(uint64_t *entry, uint64_t small, uint64_t va,
                        uint64_t size, bool one_gb)
{
    uint64_t page = one_gb ? 0 : FREE, offset = FREE - page + 5 * 4096;

    for (int cpl = 0; cpl <= 3; cpl += 3) {
        write_code(page + offset, 77);
        for (int by_cr3 = 0; by_cr3 < 2; by_cr3++) {
            *entry = small;
            invlpg(va + offset);
            check_code("small page", cpl, va + offset, 77);
            *entry = page | P | W | U | PS | A;
            invlpg(va + offset);
            if (by_cr3) {
                write_cr3(phys(pml4[0]));
            }
            check_code("joined page", cpl, va + offset, 77);
            *entry = 0;
            invlpg(va + size - 4096);
            attempt(op_read, cpl, va + offset, 0);
            check(result.vector == PF, "joined page, gone", cpl, by_cr3);
            check_code("code in a joined page, gone", cpl, va + offset, 0);
            /* The frame has other code now, which is not for this address. */
            write_code(page + offset, 78);
            check_code("new code", 0, KERNEL + page + offset, 78);
            check_code("new code in a page that is gone", cpl, va + offset, 0);
            write_code(page + offset, 77);

            /* And a large page that is split */
            *entry = page | P | W | U | PS | A;
            check_code("large page", cpl, va + offset, 77);
            *entry = small;
            invlpg(va);
            check_code("split page", cpl, va + offset, 77);
            *entry = 0;
            invlpg(va + offset);
            check_code("split page, gone", cpl, va + offset, 0);
        }
    }
}

static void test_joined_pages(bool has_1gb)
{
    uint64_t *pte = kernel(pt_small), *pde = kernel(pd_small);

    for (int i = 0; i < 512; i++) {
        pte[i] = (FREE + i * 4096) | P | W | U;
        pde[i] = (i * 0x200000ULL) | P | W | U | PS;
    }
    test_joined(kernel(&pd[0][8]), phys(pt_small) | P | W | U,
                USER + 8 * 0x200000, 0x200000, false);
    if (has_1gb) {
        test_joined(kernel(&pdpt[0][2]), phys(pd_small) | P | W | U,
                    USER + 0x80000000, 0x40000000, true);
    }
}

/*
 * A program loses a joined page while it has code of it, and another program
 * gets the memory and puts its own code there.
 */
static void test_lost_page(void)
{
    uint64_t cr3[2] = { phys(pml4[0]) | 1, phys(pml4[1]) | 2 };
    uint64_t cr4 = read_cr4(), va = USER + 8 * 0x200000 + 5 * 4096;
    uint64_t *pde = kernel(&pd[0][8]), *pte = kernel(pt_small);

    for (int i = 0; i < 512; i++) {
        pte[i] = (FREE + i * 4096) | P | U;
    }
    write_cr4(cr4 | CR4_PCIDE);
    write_cr3(cr3[1]);
    write_cr3(cr3[0]);
    write_code(FREE + 5 * 4096, 77);
    *pde = phys(pt_small) | P | W | U;
    check_code("first program", 3, va, 77);
    *pde = FREE | P | U | PS | A;
    write_cr3(cr3[0]);
    check_code("first program, joined page", 3, va, 77);
    *pde = 0;
    invlpg(va & ~0x1fffffULL);

    write_cr3(cr3[1] | CR3_NOFLUSH);
    *(uint64_t *)kernel(&pt[1][30]) = (FREE + 5 * 4096) | P | U;
    write_code(FREE + 5 * 4096, 42);
    check_code("second program", 3, USER + 30 * 4096, 42);
    write_cr3(cr3[0] | CR3_NOFLUSH);
    check_code("code of another program", 3, va, 0);

    *(uint64_t *)kernel(&pt[1][30]) = 0;
    write_cr3(cr3[0] & ~0xfffULL);
    write_cr4(cr4);
}

/* An instruction uses all pages that it is in, not only that of its start. */
static void test_crossing_code(void)
{
    static const uint8_t insns[] = { 0xb8, 55, 0, 0, 0, 0xcd, 0x80 };
    uint64_t *pte = kernel(&pt[0][20]), va = USER + 21 * 4096 - 6;

    for (int i = 0; i < sizeof(insns); i++) {
        *(uint8_t *)kernel(&data[i / 6][i < 6 ? 4090 + i : 0]) = insns[i];
    }
    for (int cpl = 0; cpl <= 3; cpl += 3) {
        uint64_t rights = P | (cpl ? U : 0);

        map(0, 20, phys(data[0]) | rights);
        map(0, 21, phys(data[1]) | rights);
        for (int i = 0; i < 3; i++) {
            check_code("code in two pages", cpl, va, 55);
            check((pte[0] & A) && (pte[1] & A), "A of code in two pages", cpl,
                  i);
            pte[0] &= ~A;
            pte[1] &= ~A;
            if (i < 2) {
                invlpg(va);
                invlpg(va + 6);
            } else {
                write_cr3(phys(pml4[0]));
            }
        }
        check_code("code in two pages", cpl, va, 55);
        /* With A clear no processor has the page in its TLB: no INVLPG. */
        pte[1] &= ~A;
        invlpg(va + 6);
        pte[1] = 0;
        attempt(op_exec, cpl, va, 0);
        check(result.vector == PF && result.cr2 == va + 6,
              "second page of an instruction, gone", cpl, 0);
        map(0, 20, 0);
        map(0, 21, 0);
    }
}

/*
 * A page that is changed or removed by a function which its code calls.  Just
 * before that the code does something else, so that an accelerator may have
 * forgotten what it knows about the page while it was executed.
 */
static volatile uint64_t returns_to;            /* new entry for the page */
static volatile bool change_caller;

static __attribute__((noinline)) void called_from_page(void)
{
    if (change_caller) {
        *(volatile uint64_t *)kernel(&pt[0][30]) = returns_to;
        invlpg(USER + 30 * 4096);
    }
}

/* @first: @length bytes of code.  RSI is @before to try it, and then @rsi. */
static void test_changed_caller(const char *what, const uint8_t *first,
                                int length, uint64_t before, uint64_t rsi)
{
    uint64_t va = USER + 30 * 4096, rights = P | W;

    for (int i = 0; i < 2; i++) {
        uint8_t *p = kernel(data[i]);

        for (int k = 0; k < length; k++) {
            *p++ = first[k];
        }
        *p++ = 0x48;                            /* movabs $function, %rax */
        *p++ = 0xb8;
        *(uint64_t *)p = (uint64_t)kernel(called_from_page);
        p[8] = 0xff;                            /* call *%rax */
        p[9] = 0xd0;
        write_code(phys(p) + 10, 1 + i);
    }
    write_code(phys(data[2]), 3);
    for (int i = 0; i < 4; i++) {
        /* Also with another page of code, which goes before that */
        bool lose_other = i & 1, remap = i & 2;

        map(0, 30, phys(data[0]) | rights);
        map(0, 31, phys(data[2]) | rights);
        change_caller = false;
        for (int k = 0; k < 2; k++) {
            attempt(op_exec, 0, va, before);
            check(result.vector == DONE && result.rax == 1, what, 0, i);
        }
        check_code("other page", 0, va + 4096, 3);
        if (lose_other) {
            *(volatile uint64_t *)kernel(&pt[0][31]) = 0;
        }
        returns_to = remap ? phys(data[1]) | rights : 0;
        change_caller = true;
        attempt(op_exec, 0, va, rsi);
        check(remap ? result.vector == DONE && result.rax == 2 :
              result.vector == PF, what, 0, i);
        write_cr0(read_cr0() | CR0_WP);
        wrmsr(0xc0000080, rdmsr(0xc0000080) | 1 << 11);
    }
    map(0, 30, 0);
    map(0, 31, 0);
}

/* Has to be the first test: some of what it is for only happens once. */
static void test_changed_callers(void)
{
    static const uint8_t many_pages[] = {
        0x89, 0xf1,                             /* mov %esi, %ecx */
        0x81, 0xe1, 0xff, 0x0f, 0, 0,           /* and $0xfff, %ecx */
        0x8a, 0x06,                             /* 1: mov (%rsi), %al */
        0x48, 0x81, 0xc6, 0, 0x10, 0, 0,        /* add $4096, %rsi */
        0xff, 0xc9,                             /* dec %ecx */
        0x75, 0xf3,                             /* jnz 1b */
    };
    static const uint8_t write_wp[] = {
        0x0f, 0x22, 0xc6,                       /* mov %rsi, %cr0 */
    };
    static const uint8_t write_nxe[] = {
        0xb9, 0x80, 0, 0, 0xc0,                 /* mov $EFER, %ecx */
        0x89, 0xf0,                             /* mov %esi, %eax */
        0x31, 0xd2,                             /* xor %edx, %edx */
        0x0f, 0x30,                             /* wrmsr */
    };

    uint64_t cr0 = read_cr0(), efer = rdmsr(0xc0000080);
    uint64_t many = USER_HIGH + 8 * 0x200000;

    /* 6 MB in the upper half which are not global */
    for (int i = 0; i < 512; i++) {
        *(uint64_t *)kernel(&pt_small[i]) = (FREE + i * 4096) | P;
    }
    for (int i = 8; i < 11; i++) {
        *(uint64_t *)kernel(&pd[0][i]) = phys(pt_small) | P;
    }
    test_changed_caller("caller that used many pages is changed", many_pages,
                        sizeof(many_pages), many + 3, many + 1500);
    test_changed_caller("caller that wrote CR0.WP is changed", write_wp,
                        sizeof(write_wp), cr0, cr0 & ~CR0_WP);
    test_changed_caller("caller that wrote EFER.NXE is changed", write_nxe,
                        sizeof(write_nxe), efer, efer & ~(1ULL << 11));
    for (int i = 8; i < 11; i++) {
        *(uint64_t *)kernel(&pd[0][i]) = 0;
    }
    write_cr3(phys(pml4[0]));
}

/* A page fault invalidates what the TLB has for its address. */
static void test_fault_invalidates(void)
{
    uint64_t *pte = kernel(&pt[0][24]), va = USER + 24 * 4096;

    /* TCG does not, and does not have this window of the engine for x86-64. */
    attempt(op_read, 3, 0xf08000001000, 0);
    if (result.vector != DONE) {
        return;
    }
    for (int cpl = 0; cpl <= 3; cpl += 3) {
        map(0, 24, phys(data[2]) | P | (cpl ? U : 0));
        attempt(op_read, cpl, va, 0);
        check(result.vector == DONE, "page that is read-only", cpl, 0);
        *pte = 0;                               /* and no INVLPG */
        attempt(op_write, cpl, va, 0);
        check(result.vector == PF, "write to a page that is read-only", cpl, 0);
        attempt(op_read, cpl, va, 0);
        check(result.vector == PF, "read after a page fault", cpl, 0);
    }
}

static void test_two_spaces(bool pcid, bool has_invpcid)
{
    uint64_t cr3[2] = { phys(pml4[0]), phys(pml4[1]) }, cr4 = read_cr4();
    uint64_t noflush = 0;

    for (int i = 0; i < 2; i++) {
        *(uint64_t *)kernel(data[3 + i]) = 100 + i;
        *(uint64_t *)kernel(&pt[i][3]) = phys(data[3 + i]) | P | U;
    }
    /* This one is only in the second space. */
    *(uint64_t *)kernel(&pt[0][4]) = 0;
    *(uint64_t *)kernel(&pt[1][4]) = phys(data[4]) | P | W | U;
    if (pcid) {
        write_cr4(cr4 | CR4_PCIDE);
        cr3[0] |= 1;
        cr3[1] |= 2;
        noflush = CR3_NOFLUSH;
        write_cr3(cr3[0]);
        write_cr3(cr3[1]);
    }
    for (int i = 0; i < 200; i++) {
        int n = i & 1;

        write_cr3(cr3[n] | noflush);
        for (int k = 0; k < 2; k++) {
            uint64_t base = k ? USER_HIGH : USER;

            attempt(op_read, i & 2 ? 3 : 0, base + 3 * 4096, 0);
            check(result.vector == DONE && result.rax == 100 + n,
                  "address space", i & 2 ? 3 : 0, i);
            attempt(op_read, i & 2 ? 3 : 0, base + 4 * 4096, 0);
            check(n ? result.vector == DONE && result.rax == 101 :
                  result.vector == PF, "other address space",
                  i & 2 ? 3 : 0, i);
        }
    }
    write_cr3(cr3[0]);
    /* A change to the other space, and three ways to make it known */
    for (int i = 0; i < 3; i++) {
        uint64_t *pte = kernel(&pt[1][3]);

        write_cr3(cr3[1]);
        attempt(op_read, 3, USER + 3 * 4096, 0);
        write_cr3(cr3[0]);
        *pte = phys(data[3 + (i & 1)]) | P;
        if (i && has_invpcid && pcid) {
            invpcid(i - 1, 2, USER + 3 * 4096);
            write_cr3(cr3[1] | noflush);
        } else {
            write_cr3(cr3[1]);
        }
        attempt(op_read, 3, USER + 3 * 4096, 0);
        check(result.vector == PF && result.error == (E_P | E_U),
              "change to another space", 3, i);
        attempt(op_read, 0, USER + 3 * 4096, 0);
        check(result.vector == DONE && result.rax == 100 + (i & 1),
              "change to another space", 0, i);
        *pte |= U;
        invlpg(USER + 3 * 4096);
        attempt(op_read, 3, USER + 3 * 4096, 0);
        check(result.vector == DONE && result.rax == 100 + (i & 1),
              "INVLPG", 3, i);
    }
    write_cr3(cr3[0] & ~0xfffULL);
    write_cr4(cr4);
}

/*
 * A page that is a page table of one address space, and then of another.  Only
 * what the first one had is invalidated, as the other never had an entry.
 */
static void test_moving_table(void)
{
    uint64_t cr3[2] = { phys(pml4[0]) | 1, phys(pml4[1]) | 2 };
    uint64_t cr4 = read_cr4(), va = USER + 5 * 0x200000;
    uint64_t *pte = kernel(pt_moving);

    *(uint64_t *)kernel(data[3]) = 100;
    *(uint64_t *)kernel(data[4]) = 101;
    write_cr4(cr4 | CR4_PCIDE);
    write_cr3(cr3[1]);
    write_cr3(cr3[0]);
    for (int cpl = 0; cpl <= 3; cpl += 3) {
        *pte = phys(data[3]) | P | U;
        *(uint64_t *)kernel(&pd[0][5]) = phys(pt_moving) | P | W | U;
        attempt(op_read, cpl, va, 0);
        check(result.vector == DONE && result.rax == 100, "first space", cpl,
              0);
        *(uint64_t *)kernel(&pd[0][5]) = 0;
        *pte = 0;
        invlpg(va);

        write_cr3(cr3[1] | CR3_NOFLUSH);
        *pte = phys(data[4]) | P | U;
        *(uint64_t *)kernel(&pd[1][5]) = phys(pt_moving) | P | W | U;
        attempt(op_read, cpl, va, 0);
        check(result.vector == DONE && result.rax == 101, "second space", cpl,
              0);
        write_cr3(cr3[0] | CR3_NOFLUSH);
        attempt(op_read, cpl, va, 0);
        check(result.vector == PF, "table of another space", cpl, 0);

        /* And back.  The first space has nothing to invalidate. */
        *(uint64_t *)kernel(&pd[1][5]) = 0;
        *pte = phys(data[3]) | P | U;
        *(uint64_t *)kernel(&pd[0][5]) = phys(pt_moving) | P | W | U;
        attempt(op_read, cpl, va, 0);
        check(result.vector == DONE && result.rax == 100, "first space again",
              cpl, 0);
        *(uint64_t *)kernel(&pd[0][5]) = 0;
        invlpg(va);
        invpcid(1, 2, 0);
    }
    write_cr3(cr3[0] & ~0xfffULL);
    write_cr4(cr4);
}

/*
 * Many PCIDs in turn, each of them with one of two address spaces: more than
 * a TLB may keep, so that some are dropped and others are not.
 */
static void test_many_pcids(bool has_invpcid)
{
    uint64_t cr4 = read_cr4(), va = USER + 6 * 4096, last = 0;
    uint32_t x = 1;

    for (int i = 0; i < 2; i++) {
        *(uint64_t *)kernel(data[3 + i]) = 100 + i;
        *(uint64_t *)kernel(&pt[i][6]) = phys(data[3 + i]) | P | U;
    }
    write_cr3(phys(pml4[0]));
    write_cr4(cr4 | CR4_PCIDE);
    for (uint64_t pcid = 1; pcid <= 12; pcid++) {
        write_cr3(phys(pml4[pcid & 1]) | pcid);
        attempt(op_read, 3, va, 0);
    }
    for (int i = 0; i < 600; i++) {
        uint64_t pcid, n;

        pcid = next_random(&x, 12) + 1;
        n = pcid & 1;
        write_cr3(phys(pml4[n]) | pcid | CR3_NOFLUSH);
        attempt(op_read, i & 2 ? 3 : 0, va, 0);
        check(result.vector == DONE && result.rax == 100 + n +
              (n ? last & 1 : 0), "many PCIDs", i & 2 ? 3 : 0, i);
        if (i % 50 == 49) {
            /* The page of all odd ones changes, and each is told so. */
            last++;
            *(uint64_t *)kernel(&pt[1][6]) = phys(data[4 + (last & 1)]) |
                                             P | U;
            *(uint64_t *)kernel(data[5]) = 102;
            for (pcid = 1; pcid <= 12; pcid += 2) {
                if (has_invpcid) {
                    invpcid(last & 2 ? 1 : 0, pcid, va);
                } else {
                    write_cr3(phys(pml4[1]) | pcid);
                }
            }
        }
    }
    write_cr3(phys(pml4[1]) | 1);
    attempt(op_read, 3, va, 0);
    write_cr3(phys(pml4[0]));
    /* This drops what there is for all of them. */
    write_cr4(cr4);
    *(uint64_t *)kernel(&pt[1][6]) = 0;
    write_cr4(cr4 | CR4_PCIDE);
    write_cr3(phys(pml4[1]) | 1 | CR3_NOFLUSH);
    attempt(op_read, 3, va, 0);
    check(result.vector == PF, "PCIDs turned off and on", 3, 0);
    write_cr3(phys(pml4[0]));
    write_cr4(cr4);
    *(uint64_t *)kernel(&pt[0][6]) = 0;
}

static void test_code_changes(void)
{
    uint8_t *page = kernel(data[5]);

    map(0, 5, phys(data[5]) | P | W | U);
    write_code(phys(page), 0);
    for (int i = 0; i < 100; i++) {
        int cpl = i & 1 ? 3 : 0;

        if (i & 2) {
            page[1] = i;
        } else {
            attempt(op_write, 3, USER + 5 * 4096,
                    0x0080cd00000000b8 | i << 8);
        }
        attempt(op_exec, cpl, USER + 5 * 4096, 0);
        check(result.vector == DONE && result.rax == i, "changed code", cpl, i);
    }
    /* Another frame at the same address */
    for (int i = 0; i < 7; i++) {
        data[6][i] = page[i];
    }
    data[6][1] = 200;
    map(0, 5, phys(data[6]) | P | U);
    attempt(op_exec, 3, USER + 5 * 4096, 0);
    check(result.vector == DONE && result.rax == 200, "remapped code", 3, 0);
    map(0, 5, phys(data[6]) | P | U | NX);
    attempt(op_exec, 3, USER + 5 * 4096, 0);
    check(result.vector == PF && result.error == (E_P | E_U | E_I),
          "code that is not executable any more", 3, 0);

    /* Code that changes itself */
    map(0, 511, phys(ops) | P | W | U);
    for (int cpl = 0; cpl <= 3; cpl += 3) {
        uint8_t *p = kernel(op_modify);

        p[8] = 1;
        attempt(op_modify, cpl, 0, 0);
        check(result.vector == DONE && result.rax == 2, "own code", cpl, 0);
    }
    map(0, 511, phys(ops) | P | U);
}

static void test_privileged(void)
{
    static const char *const op[] = {
        op_hlt, op_cli, op_read_cr3, op_write_cr3, op_invlpg, op_lgdt, op_ltr,
        op_rdmsr, op_wrmsr, op_swapgs, op_in, op_out, op_clts, op_sysret,
    };

    for (int i = 0; i < sizeof(op) / sizeof(op[0]); i++) {
        attempt(op[i], 3, USER + 4096, 0);
        check(result.vector == GP && !result.error &&
              result.rip == OPS + (phys(op[i]) - phys(ops)),
              "privileged instruction", 3, i);
    }
    attempt(op_ud, 3, 0, 0);
    check(result.vector == UD, "UD2", 3, 0);
    /* Not as if there was a double fault or a page fault */
    attempt(op_int8, 3, 0, 0);
    check(result.vector == GP && result.error == 8 * 8 + 2, "INT 8", 3, 0);
    attempt(op_int14, 3, 0, 0);
    check(result.vector == GP && result.error == 14 * 8 + 2, "INT 14", 3, 0);
}

int main(void)
{
    uint32_t b, c, b7, c7;
    bool smep, pcid;

    setup();
    KERNEL_HALF("add");

    cpuid(1, &b, &c);
    cpuid(7, &b7, &c7);
    smep = b7 & 1 << 7;
    pcid = c & 1 << 17;
    test_changed_callers();
    test_rights(false);
    if (smep) {
        write_cr4(read_cr4() | CR4_SMEP);
        test_rights(true);
        write_cr4(read_cr4() & ~CR4_SMEP);
    }
    test_reserved();
    test_kernel_memory();
    test_canonical();
    test_two_pages();
    test_large();
    test_large_flush(kernel(&pd[0][3]), USER + 0x600000,
                     phys(ops) & ~0x1fffffULL);
    if (cpuid_edx(0x80000001) & 1 << 26) {
        test_large_flush(kernel(&pdpt[0][1]), USER + 0x40000000, 0);
    }
    test_joined_pages(cpuid_edx(0x80000001) & 1 << 26);
    test_crossing_code();
    test_fault_invalidates();
    test_two_spaces(false, false);
    if (pcid) {
        test_lost_page();
        test_two_spaces(true, b7 & 1 << 10);
        if (b7 & 1 << 10) {
            test_moving_table();
        }
        test_many_pcids(b7 & 1 << 10);
    }
    test_code_changes();
    test_privileged();

    KERNEL_HALF("sub");
    ml_printf("%d failures%s%s\n", failures, smep ? ", with SMEP" : "",
              pcid ? ", with PCID" : "");
    return failures != 0;
}
