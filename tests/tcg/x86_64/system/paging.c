/*
 * What page tables, privilege levels and canonical addresses allow
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The kernel of this test runs in the upper half of the address space, as that
 * of an operating system does.  It tries each kind of access, from CPL 0 and
 * from CPL 3, and compares the exception with what the architecture prescribes.
 */
#include <stdint.h>
#include <stdbool.h>
#include <minilib.h>

#define KERNEL          0xffff800000000000ULL   /* the first 4 GB of memory */
#define USER            0x0000008000000000ULL   /* 512 pages */
#define USER_HIGH       0xffffff8000000000ULL   /* the same */
#define OPS             (USER + 511 * 4096)     /* the page with op_*() */

#define P               1ULL
#define W               2ULL
#define U               4ULL
#define A               0x20ULL
#define D               0x40ULL
#define PS              0x80ULL
#define G               0x100ULL
#define RESERVED        (1ULL << 51)
#define NX              (1ULL << 63)
#define ADDR            0x000ffffffffff000ULL

/* Error code of #PF */
#define E_P             1
#define E_W             2
#define E_U             4
#define E_RSVD          8
#define E_I             16

#define CR0_WP          (1ULL << 16)
#define CR4_PGE         (1ULL << 7)
#define CR4_PCIDE       (1ULL << 17)
#define CR4_SMEP        (1ULL << 20)
#define CR3_NOFLUSH     (1ULL << 63)

#define KERNEL_CS       0x08
#define KERNEL_SS       0x10
#define USER_SS         0x1b
#define USER_CS         0x23
#define TSS             0x28

#define UD              6
#define SS              12
#define GP              13
#define PF              14
#define DONE            0x80

typedef uint64_t Table[512] __attribute__((aligned(4096)));

static Table pml4[2], pdpt_kernel, pdpt[2], pd[2], pt[2], pt_rights, pt_moving;
static uint8_t data[8][4096] __attribute__((aligned(4096)));
static uint8_t stacks[2][4096] __attribute__((aligned(16)));
static uint64_t gdt[8];
static uint32_t tss[26];
static struct {
    uint16_t offset0, cs, flags, offset1;
    uint32_t offset2, zero;
} idt[256];

static int failures;

/* What the last attempt ended with */
struct {
    uint64_t rax, rcx, rsi, rdi, vector, error, rip;
    uint64_t cr2;
    uint64_t rsp;               /* of attempt() */
} result;

/* ---- Attempts ---- */

void attempt_asm(uint64_t rip, uint64_t cs, uint64_t ss, uint64_t rdi,
                 uint64_t rsi, uint64_t rsp);
extern const char vectors[], ops[];

asm("    .text\n"
    /* Goes to an address, and returns with the next exception. */
    "attempt_asm:\n"
    "    push %rbx\n"
    "    push %rbp\n"
    "    push %r12\n"
    "    push %r13\n"
    "    push %r14\n"
    "    push %r15\n"
    "    mov %rsp, result+64(%rip)\n"
    "    push %rdx\n"
    "    push %r9\n"
    "    push $2\n"
    "    push %rsi\n"
    "    push %rdi\n"
    "    mov %rcx, %rdi\n"
    "    mov %r8, %rsi\n"
    "    mov $16, %ecx\n"
    "    cld\n"
    "    iretq\n"
    "exception:\n"
    "    cld\n"
    "    mov %rax, result+0(%rip)\n"
    "    mov %rcx, result+8(%rip)\n"
    "    mov %rsi, result+16(%rip)\n"
    "    mov %rdi, result+24(%rip)\n"
    "    pop result+32(%rip)\n"
    "    pop result+40(%rip)\n"
    "    pop result+48(%rip)\n"
    "    mov %cr2, %rax\n"
    "    mov %rax, result+56(%rip)\n"
    "    mov result+64(%rip), %rsp\n"
    "    pop %r15\n"
    "    pop %r14\n"
    "    pop %r13\n"
    "    pop %r12\n"
    "    pop %rbp\n"
    "    pop %rbx\n"
    "    ret\n"
    "    .balign 16\n"
    "vectors:\n"
    "    i = 0\n"
    "    .rept 256\n"
    "    .balign 16\n"
    "    .if i != 8 && (i < 10 || i > 14) && i != 17\n"
    "    push $0\n"
    "    .endif\n"
    "    push $i\n"
    "    jmp exception\n"
    "    i = i + 1\n"
    "    .endr\n"

    "    .balign 4096\n"
    "ops:\n"
#define OP(name, code) \
    "    .balign 32\n" #name ": " code "\n    int $0x80\n"
    OP(op_read, "mov (%rdi), %rax")
    OP(op_write, "mov %rsi, (%rdi)")
    OP(op_add, "lock addq $1, (%rdi)")
    OP(op_exec, "jmp *%rdi")
    OP(op_pop, "mov %rdi, %rsp\n pop %rax")
    OP(op_push, "mov %rdi, %rsp\n push %rsi")
    OP(op_read_rbp, "mov %rdi, %rbp\n mov (%rbp), %rax")
    OP(op_read_sse, "movups (%rdi), %xmm0")
    OP(op_write_sse, "movups %xmm0, (%rdi)")
    OP(op_copy, "rep movsb")
    OP(op_store, "mov %rsi, %rax\n rep stosb")
    OP(op_hlt, "hlt")
    OP(op_cli, "cli")
    OP(op_read_cr3, "mov %cr3, %rax")
    OP(op_write_cr3, "mov %rax, %cr3")
    OP(op_invlpg, "invlpg (%rdi)")
    OP(op_lgdt, "lgdt (%rdi)")
    OP(op_ltr, "ltr %ax")
    OP(op_rdmsr, "rdmsr")
    OP(op_wrmsr, "wrmsr")
    OP(op_swapgs, "swapgs")
    OP(op_in, "in $0x80, %al")
    OP(op_out, "out %al, $0x80")
    OP(op_clts, "clts")
    OP(op_sysret, "sysretq")
    OP(op_ud, "ud2")
    OP(op_int8, "int $8")
    OP(op_int14, "int $14")
    /* The write changes the instruction that follows. */
    OP(op_modify, "movb $2, 1f+1(%rip)\n 1: mov $1, %eax")
    "    .balign 4096\n");

extern const char op_read[], op_write[], op_add[], op_exec[], op_pop[],
    op_push[], op_read_rbp[], op_read_sse[], op_write_sse[], op_copy[],
    op_store[], op_hlt[], op_cli[], op_read_cr3[], op_write_cr3[], op_invlpg[],
    op_lgdt[], op_ltr[], op_rdmsr[], op_wrmsr[], op_swapgs[], op_in[], op_out[],
    op_clts[], op_sysret[], op_ud[], op_int8[],
    op_int14[], op_modify[];

static uint64_t phys(const volatile void *p)
{
    return (uint64_t)p & 0xffffffff;
}

static void *kernel(const volatile void *p)
{
    return (void *)(KERNEL + phys(p));
}

/* Lets CPL 3 or CPL 0 do one of the ops. */
static uint64_t attempt(const char *op, int cpl, uint64_t rdi, uint64_t rsi)
{
    if (cpl) {
        attempt_asm(OPS + (phys(op) - phys(ops)), USER_CS, USER_SS, rdi, rsi,
                    OPS);
    } else {
        attempt_asm((uint64_t)kernel(op), KERNEL_CS, KERNEL_SS, rdi, rsi,
                    (uint64_t)kernel(stacks[1] + 2048));
    }
    return result.vector;
}

static void check(bool ok, const char *what, int cpl, uint64_t info)
{
    if (!ok) {
        failures++;
        if (failures < 20) {
            ml_printf("FAIL %s, CPL %d, 0x%lx: vector %d error 0x%lx "
                      "cr2 0x%lx rip 0x%lx\n", what, cpl, info,
                      (int)result.vector, result.error, result.cr2, result.rip);
        }
    }
}

/* ---- Registers ---- */

static uint64_t read_cr0(void)
{
    uint64_t v;

    asm volatile("mov %%cr0, %0" : "=r" (v));
    return v;
}

static uint64_t read_cr4(void)
{
    uint64_t v;

    asm volatile("mov %%cr4, %0" : "=r" (v));
    return v;
}

static void write_cr0(uint64_t v)
{
    asm volatile("mov %0, %%cr0" :: "r" (v) : "memory");
}

static void write_cr4(uint64_t v)
{
    asm volatile("mov %0, %%cr4" :: "r" (v) : "memory");
}

static void write_cr3(uint64_t v)
{
    asm volatile("mov %0, %%cr3" :: "r" (v) : "memory");
}

static void invlpg(uint64_t va)
{
    asm volatile("invlpg (%0)" :: "r" (va) : "memory");
}

static void invpcid(uint64_t type, uint64_t pcid, uint64_t va)
{
    uint64_t descriptor[2] = { pcid, va };

    asm volatile("invpcid %0, %1" :: "m" (descriptor), "r" (type) : "memory");
}

static void wrmsr(uint32_t msr, uint64_t v)
{
    asm volatile("wrmsr" :: "c" (msr), "a" ((uint32_t)v),
                 "d" ((uint32_t)(v >> 32)));
}

static uint64_t rdmsr(uint32_t msr)
{
    uint32_t a, d;

    asm volatile("rdmsr" : "=a" (a), "=d" (d) : "c" (msr));
    return a | (uint64_t)d << 32;
}

static void cpuid(uint32_t leaf, uint32_t *b, uint32_t *c)
{
    uint32_t a = leaf, d;

    *c = 0;
    asm volatile("cpuid" : "+a" (a), "=b" (*b), "+c" (*c), "=d" (d));
}

static uint32_t cpuid_edx(uint32_t leaf)
{
    uint32_t a = leaf, b, c = 0, d;

    asm volatile("cpuid" : "+a" (a), "=b" (b), "+c" (c), "=d" (d));
    return d;
}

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

static void map(int space, int n, uint64_t entry)
{
    *(uint64_t *)kernel(&pt[space][n]) = entry;
    invlpg(USER + n * 4096);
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

        x = x * 1103515245 + 12345;
        pcid = (x >> 16) % 12 + 1;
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
    /* mov $n, %eax; int $0x80 */
    page[0] = 0xb8;
    page[2] = page[3] = page[4] = 0;
    page[5] = 0xcd;
    page[6] = 0x80;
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

/* ---- Setup ---- */

static void setup(void)
{
    uint64_t cr3, base = KERNEL + phys(tss);
    const uint64_t *boot;
    struct {
        uint16_t limit;
        uint64_t base;
    } __attribute__((packed)) r;

    /* The tables of boot.S map 4 GB, with all rights. */
    asm volatile("mov %%cr3, %0" : "=r" (cr3));
    boot = (const uint64_t *)(*(uint64_t *)(cr3 & ADDR) & ADDR);
    for (int i = 0; i < 4; i++) {
        pdpt_kernel[i] = boot[i] & ~U;
    }
    for (int i = 0; i < 2; i++) {
        /* The program has some absolute addresses. */
        pml4[i][0] = phys(pdpt_kernel) | P | W;
        pml4[i][256] = phys(pdpt_kernel) | P | W;
        pml4[i][1] = phys(pdpt[i]) | P | W | U;
        pml4[i][511] = phys(pdpt[i]) | P | W | U;
        pdpt[i][0] = phys(pd[i]) | P | W | U;
        pd[i][0] = phys(pt[i]) | P | W | U;
        pt[i][511] = phys(ops) | P | U;
    }
    wrmsr(0xc0000080, rdmsr(0xc0000080) | 1 << 11 | 1); /* EFER.NXE, SCE */
    write_cr0((read_cr0() & ~(3ULL << 2)) | CR0_WP);    /* EM, TS */
    write_cr4(read_cr4() | CR4_PGE | 3 << 9);           /* SSE */
    write_cr3(phys(pml4[0]));

    gdt[1] = 0x00af9b000000ffff;
    gdt[2] = 0x00cf93000000ffff;
    gdt[3] = 0x00cff3000000ffff;
    gdt[4] = 0x00affb000000ffff;
    gdt[5] = 0x0000890000000067 | (base & 0xffffff) << 16 |
             (base >> 24 & 0xff) << 56;
    gdt[6] = base >> 32;
    /* RSP0 and IST1 */
    for (int i = 0; i < 2; i++) {
        uint64_t top = KERNEL + phys(stacks[0] + 2048 * (i + 1));

        tss[i ? 9 : 1] = top;
        tss[i ? 10 : 2] = top >> 32;
    }
    tss[25] = sizeof(tss) << 16;                /* no I/O permissions */
    for (int i = 0; i < 256; i++) {
        uint64_t entry = KERNEL + phys(vectors) + 16 * i;

        idt[i].offset0 = entry;
        idt[i].offset1 = entry >> 16;
        idt[i].offset2 = entry >> 32;
        idt[i].cs = KERNEL_CS;
        /* A present gate, for CPL 3 if it is that of INT 0x80 */
        idt[i].flags = i == 0x80 ? 0xee00 : 0x8e01;
    }
    r.limit = sizeof(gdt) - 1;
    r.base = KERNEL + phys(gdt);
    asm volatile("lgdt %0" :: "m" (r));
    r.limit = sizeof(idt) - 1;
    r.base = KERNEL + phys(idt);
    asm volatile("lidt %0\n"
                 "ltr %w1\n"
                 "mov %2, %%ds\n"
                 "mov %2, %%es\n"
                 "mov %2, %%ss\n"
                 :: "m" (r), "r" (TSS), "r" (KERNEL_SS));
}

int main(void)
{
    uint32_t b, c, b7, c7;
    bool smep, pcid;

    setup();
    /* From here on in the upper half, with a stack there, too */
    asm volatile("lea 1f(%%rip), %%rax\n"
                 "add %0, %%rax\n"
                 "add %0, %%rsp\n"
                 "jmp *%%rax\n"
                 "1:" :: "r" (KERNEL) : "rax", "memory");

    cpuid(1, &b, &c);
    cpuid(7, &b7, &c7);
    smep = b7 & 1 << 7;
    pcid = c & 1 << 17;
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
    test_two_spaces(false, false);
    if (pcid) {
        test_two_spaces(true, b7 & 1 << 10);
        if (b7 & 1 << 10) {
            test_moving_table();
        }
        test_many_pcids(b7 & 1 << 10);
    }
    test_code_changes();
    test_privileged();

    asm volatile("lea 1f(%%rip), %%rax\n"
                 "sub %0, %%rax\n"
                 "sub %0, %%rsp\n"
                 "jmp *%%rax\n"
                 "1:" :: "r" (KERNEL) : "rax", "memory");
    ml_printf("%d failures%s%s\n", failures, smep ? ", with SMEP" : "",
              pcid ? ", with PCID" : "");
    return failures != 0;
}
