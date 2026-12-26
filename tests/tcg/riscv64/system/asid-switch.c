/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A TLB that keeps the entries of an ASID while another one is in use, checked
 * against a model: a few ASIDs, more than QEMU keeps the entries of, have some
 * pages, one of 64 KiB (Svnapot) and one of 2 MiB at the same addresses, each
 * its own. At random, change the ASID, turn translation off and on, or map
 * another page in any ASID and flush that with one of the forms of SFENCE.VMA
 * or SINVAL.VMA. A load, a store and a call must always go to the page that is
 * mapped.
 *
 * Runs in S-mode.
 */

#include <stdint.h>
#include <minilib.h>

asm("    .text\n"
    "    .global _start\n"
    "_start:\n"
    "    la sp, stack + 16384\n"
    "    la t0, exit_trap\n"
    "    csrw mtvec, t0\n"
    /* PMP: everything, for S-mode too */
    "    li t0, -1\n"
    "    csrw pmpaddr0, t0\n"
    "    li t0, 0x1f\n"
    "    csrw pmpcfg0, t0\n"
    /* MRET to S-mode */
    "    li t0, 3 << 11\n"
    "    csrc mstatus, t0\n"
    "    li t0, 1 << 11\n"
    "    csrs mstatus, t0\n"
    "    la t0, 1f\n"
    "    csrw mepc, t0\n"
    "    mret\n"
    "1:  call main\n"
    "    j exit_test\n"
    "    .balign 4\n"
    /* Any exception is a failure. */
    "exit_trap:\n"
    "    li a0, 2\n"
    "exit_test:\n"
    "    la a1, exit_args\n"
    "    li t0, 0x20026\n"
    "    sd t0, 0(a1)\n"
    "    sd a0, 8(a1)\n"
    "    li a0, 0x20\n"
    "    .option push\n"
    "    .option norvc\n"
    "    .balign 16\n"
    "    slli zero, zero, 0x1f\n"
    "    ebreak\n"
    "    srai zero, zero, 0x7\n"
    "    .option pop\n"
    "    j .\n");
uint64_t exit_args[2];
uint8_t stack[16384] __attribute__((aligned(16)));

void __sys_outc(char c)
{
    *(volatile uint8_t *)0x10000000 = c;
}

#define PAGE 4096
#define NAPOT (1ul << 16)
#define MEGA (1ul << 21)
#define NB_ASIDS 11
#define NB_PAGES 6      /* at VIRT in each ASID */
#define NB_FRAMES 24    /* that they can map */
#define NB_LARGE_FRAMES 6
/* After the pages, one of 64 KiB and one of 2 MiB */
#define PAGE_NAPOT NB_PAGES
#define PAGE_MEGA (NB_PAGES + 1)

/* In a gigapage of their own */
#define VIRT (0x4000000000ul - 0x40000000ul)
#define VIRT_NAPOT (VIRT + NAPOT)
#define VIRT_MEGA (VIRT + MEGA)
#define MEGA_FRAMES 0x82000000ul

#define PTE_V 1
#define PTE_LEAF 0xcf   /* V, R, W, X, A, D */

/* Each frame has its number and a place to store to, and a function. */
struct frame {
    uint64_t number, stored;
    uint32_t code[2];
};

static uint8_t frames[NB_FRAMES][PAGE] __attribute__((aligned(PAGE)));
static uint64_t l1[NB_ASIDS][512] __attribute__((aligned(PAGE)));
static uint64_t l2[NB_ASIDS][512] __attribute__((aligned(PAGE)));
static uint64_t l3[NB_ASIDS][512] __attribute__((aligned(PAGE)));

/* The model: which frame each has mapped, and the ASID */
static int mapped[NB_ASIDS][NB_PAGES + 2];
static int asid;

static uint64_t rng(void)
{
    static uint64_t x = 88172645463325252ull;

    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    return x >> 5;
}

static uintptr_t frame_address(int page, int frame)
{
    switch (page) {
    case PAGE_NAPOT:
        return MEGA_FRAMES + NB_LARGE_FRAMES * MEGA + frame * NAPOT;
    case PAGE_MEGA:
        return MEGA_FRAMES + frame * MEGA;
    default:
        return (uintptr_t)frames[frame];
    }
}

static uintptr_t page_address(int page)
{
    return page == PAGE_NAPOT ? VIRT_NAPOT :
           page == PAGE_MEGA ? VIRT_MEGA : VIRT + page * PAGE;
}

static uintptr_t page_size(int page)
{
    return page == PAGE_NAPOT ? NAPOT : page == PAGE_MEGA ? MEGA : PAGE;
}

/* What is in a frame, which says what it is */
static int frame_number(int page, int frame)
{
    return page == PAGE_NAPOT ? 200 + frame :
           page == PAGE_MEGA ? 100 + frame : frame;
}

static int random_frame(int page)
{
    return rng() % (page < NB_PAGES ? NB_FRAMES : NB_LARGE_FRAMES);
}

static void map(int i, int page, int frame)
{
    volatile uint64_t *pte = page == PAGE_MEGA ? &l2[i][1] :
                             &l3[i][(page_address(page) - VIRT) / PAGE];
    uint64_t value = frame_address(page, frame) >> 12 << 10 | PTE_LEAF;

    if (page == PAGE_NAPOT) {
        for (int n = 0; n < 16; n++) {
            pte[n] = value | 1ul << 63 | 8 << 10;
        }
    } else {
        *pte = value;
    }
    mapped[i][page] = frame;
}

static void use(int i)
{
    asm volatile("csrw satp, %0"
                 : : "r"(8ul << 60 | (uint64_t)(i * 5 + 1) << 44 |
                         (uintptr_t)l1[i] >> 12) : "memory");
    asid = i;
}

/* Whether page is what the model says. For a megapage, somewhere in it */
static int check(int page)
{
    int frame = mapped[asid][page];
    uintptr_t at = page_address(page);
    /* 16 parts of the larger ones have a struct frame. */
    uintptr_t ofs = page < NB_PAGES ? 0 : (rng() & 15) * page_size(page) / 16;
    volatile struct frame *virt = (void *)(at + ofs);
    volatile struct frame *phys = (void *)(frame_address(page, frame) + ofs);
    uint64_t value = rng();
    int number = frame_number(page, frame);

    virt->stored = value;
    return virt->number == number && phys->stored == value &&
           ((int (*)(void))&virt->code)() == number;
}

/* Flushes page of the ASID i. */
static void flush(int i, int page)
{
    /* Any address in it will do. */
    uintptr_t at = page_address(page) + (rng() & (page_size(page) - 8));
    uint64_t id = i * 5 + 1;

    switch (rng() % 10) {
    case 0:
        asm volatile("sfence.vma" : : : "memory");
        break;
    case 1:
    case 2:
        asm volatile("sfence.vma zero, %0" : : "r"(id) : "memory");
        break;
    case 3:
    case 4:
        asm volatile("sfence.vma %0" : : "r"(at) : "memory");
        break;
    case 5:
    case 6:
        asm volatile(".option push\n\t"
                     ".option arch, +svinval\n\t"
                     "sfence.w.inval\n\t"
                     "sinval.vma %0, %1\n\t"
                     "sfence.inval.ir\n\t"
                     ".option pop" : : "r"(at), "r"(id) : "memory");
        break;
    default:
        asm volatile("sfence.vma %0, %1" : : "r"(at), "r"(id) : "memory");
        break;
    }
}

static void fill(struct frame *f, int number)
{
    f->number = number;
    f->code[0] = number << 20 | 0x513;  /* li a0, number */
    f->code[1] = 0x8067;                /* ret */
}

int main(void)
{
    for (int i = 0; i < NB_FRAMES; i++) {
        fill((void *)frames[i], i);
    }
    for (int page = PAGE_NAPOT; page <= PAGE_MEGA; page++) {
        for (int i = 0; i < NB_LARGE_FRAMES; i++) {
            for (int j = 0; j < 16; j++) {
                fill((void *)(frame_address(page, i) +
                              j * page_size(page) / 16),
                     frame_number(page, i));
            }
        }
    }
    asm volatile("fence.i");

    for (int i = 0; i < NB_ASIDS; i++) {
        /* The UART and RAM, as gigapages */
        l1[i][0] = PTE_LEAF;
        l1[i][2] = 0x80000ul << 10 | PTE_LEAF;
        l1[i][255] = (uintptr_t)l2[i] >> 12 << 10 | PTE_V;
        l2[i][0] = (uintptr_t)l3[i] >> 12 << 10 | PTE_V;
        for (int page = 0; page <= PAGE_MEGA; page++) {
            map(i, page, random_frame(page));
        }
    }

    use(0);
    asm volatile("sfence.vma" : : : "memory");

    for (int n = 0; n < 300000; n++) {
        int page = rng() % (PAGE_MEGA + 1);

        if (rng() % 64 == 0) {
            /* All is mapped where it is, so S-mode can go on in Bare. */
            asm volatile("csrw satp, zero" : : : "memory");
            use(rng() % NB_ASIDS);
        }
        if (rng() % 4 == 0) {
            /* Mostly between a few, whose entries are kept */
            use(rng() % (rng() % 4 ? 5 : NB_ASIDS));
        }
        if (rng() % 4 == 0) {
            int i = rng() % 2 ? asid : rng() % NB_ASIDS;

            map(i, page, random_frame(page));
            flush(i, page);
        }
        if (rng() % 4 == 0) {
            /* SUM, as QEMU has a TLB of its own for that */
            asm volatile("csrc sstatus, %0; csrs sstatus, %1"
                         : : "r"(1l << 18), "r"((rng() & 1) << 18));
        }
        if (!check(page)) {
            ml_printf("FAIL: step %d, ASID %d, page %d\n", n, asid, page);
            return 1;
        }
    }
    return 0;
}
