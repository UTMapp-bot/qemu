/*
 * hvdbt: internals of the monitor
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The monitor runs at EL1, one instance on each vCPU, with interrupts masked.
 * It is entered from EL0 only, so there is one level of it.
 */
#ifndef HVDBT_MONITOR_H
#define HVDBT_MONITOR_H

#include "../abi.h"

#define READ_ONCE(x)        __atomic_load_n(&(x), __ATOMIC_RELAXED)
#define WRITE_ONCE(x, v)    __atomic_store_n(&(x), (v), __ATOMIC_RELAXED)
#define READ_SYSREG(r) ({                               \
        uint64_t v_;                                    \
        asm volatile("mrs %0, " #r : "=r" (v_));        \
        v_;                                             \
    })
#define WRITE_SYSREG(r, v) \
    asm volatile("msr " #r ", %x0" :: "rZ" ((uint64_t)(v)))
#define ISR_I               (1 << 7)    /* of ISR_EL1: an IRQ is pending */
#define isb()               asm volatile("isb" ::: "memory")
#define dsb_ish()           asm volatile("dsb ish" ::: "memory")
#define dsb_ishst()         asm volatile("dsb ishst" ::: "memory")
#define smp_mb()            asm volatile("dmb ish" ::: "memory")

#define PRIV(off)           ((void *)(PRIV_VA + (off)))
#define RAM(gpa)            ((void *)(RAM_VA + (gpa)))

/* No instruction is at this address, as it would wrap around. */
#define NO_SHADOW   (~0ULL)

/* RFLAGS */
#define FL_CF       0x1
#define FL_FIXED    0x2
#define FL_PF       0x4
#define FL_AF       0x10
#define FL_ZF       0x40
#define FL_SF       0x80
#define FL_TF       0x100
#define FL_IF       0x200
#define FL_DF       0x400
#define FL_OF       0x800
#define FL_IOPL     0x3000
#define FL_NT       0x4000
#define FL_RF       0x10000
#define FL_VM       0x20000
#define FL_AC       0x40000
#define FL_ID       0x200000
#define FL_ARITH    (FL_CF | FL_PF | FL_AF | FL_ZF | FL_SF | FL_OF)
/* RF is only seen in the image of an exception. */
#define FL_ALL      (FL_ARITH | FL_FIXED | FL_TF | FL_IF | FL_DF | FL_IOPL | \
                     FL_NT | FL_AC | FL_ID)

#define CR0_PE      (1u << 0)
#define CR0_MP      (1u << 1)
#define CR0_EM      (1u << 2)
#define CR0_TS      (1u << 3)
#define CR0_WP      (1u << 16)
#define CR0_AM      (1u << 18)
#define CR0_PG      (1u << 31)
#define CR4_TSD     (1u << 2)
#define CR4_PSE     (1u << 4)
#define CR4_PAE     (1u << 5)
#define CR4_PGE     (1u << 7)
#define CR4_OSXMMEXCPT (1u << 10)
#define CR4_FSGSBASE (1u << 16)
#define CR4_PCIDE   (1u << 17)
#define CR4_OSXSAVE (1u << 18)
#define CR4_SMEP    (1u << 20)
#define CR3_NOFLUSH (1ULL << 63)
#define EFER_SCE    (1u << 0)
#define EFER_NXE    (1u << 11)

/* Error code of a page fault, and what a walk is for */
#define PF_P        1
#define PF_W        2
#define PF_U        4
#define PF_RSVD     8
#define PF_I        16

enum { EXC_DE = 0, EXC_BP = 3, EXC_UD = 6, EXC_NM = 7, EXC_DF = 8,
       EXC_TS = 10, EXC_NP = 11, EXC_SS = 12, EXC_GP = 13, EXC_PF = 14,
       EXC_MF = 16, EXC_XM = 19 };

enum { SEG_ES, SEG_CS, SEG_SS, SEG_DS, SEG_FS, SEG_GS };

/* A translation of the guest's page tables */
typedef struct Walk {
    bool ok;
    uint32_t error;             /* of the page fault, if not ok */
    uint64_t gpa;
    uint32_t level;             /* 0: 4 KB, 1: 2 MB, 2: 1 GB */
    bool user, write, exec;     /* rights in all levels together */
    bool upper_user, upper_write; /* without the last one */
    bool dirty, global;
    uint64_t entry_gpa;         /* where the last entry is */
    uint64_t entry;
} Walk;

/* x86 page table entries */
#define X_P             1ULL
#define X_W             2ULL
#define X_U             4ULL
#define X_A             0x20ULL
#define X_D             0x40ULL
#define X_PS            0x80ULL
#define X_G             0x100ULL
#define X_NX            (1ULL << 63)
#define X_ADDR          0x000ffffffffff000ULL

/* Pages of the table pool, by their numbers from 1.  0: none */
typedef struct TableList {
    uint32_t first, last;
} TableList;

/* A leaf table in the trees of a space */
typedef struct LinkedLeaf {
    uint64_t va;
    uint32_t leaf;
} LinkedLeaf;

/* One pair of page table roots */
#define SPACE_LEAVES 32
typedef struct Space {
    uint64_t flushed;           /* see mmu.c about epochs */
    uint32_t asid;              /* 0: needs one */
    uint32_t root;              /* index of the two pages at OFF_ROOTS */
    TableList tables;           /* its pages of the table pool */
    bool shares_kernel;         /* TTBR1 has the tree for global pages */
    bool stale;                 /* flushed, and not checked or emptied yet */
    bool has_1gb;               /* parts of 1 GB pages */
    uint32_t linked_count;      /* can be more than there is room for */
    LinkedLeaf linked[SPACE_LEAVES];
} Space;

/* Pages that a lookup table has code of */
#define MAP_PAGES 1024
#define MAP_LARGE 64
#define MAP_LOCAL 64
typedef struct CodeMap {
    uint64_t page[MAP_PAGES];   /* address, bit 0: global */
    uint32_t frame[MAP_PAGES];
    uint16_t find[2 * MAP_PAGES]; /* hash table of indices, plus 1 */
    uint32_t count, local_count;
    uint16_t local[MAP_LOCAL];  /* the first of those that are not global */
    uint64_t large[MAP_LARGE];  /* large pages: address, and the level */
    uint32_t large_count;       /* MAP_LARGE + 1: there are others, too */
    uint64_t large_first, large_last; /* bytes: all of them are in between */
    uint64_t rstack;            /* R_RS while it is not in use */
    bool ready;                 /* its page tables exist */
    uint8_t check;              /* what may have changed: CHECK_* */
    bool compat;                /* the return stack is that of 32-bit code */
} CodeMap;

enum { CHECK_NOTHING, CHECK_LOCAL, CHECK_ALL, CHECK_EMPTY };

/* A word of the code cache, 0 if there is none, and the block that has it */
#define FOUND_BLOCKS 64
typedef struct FoundBlock {
    uint32_t word, block;
} FoundBlock;

typedef struct SpacePair {
    uint64_t cr3;               /* with PCID; ~0: free */
    uint64_t used;
    Space user, kernel;
} SpacePair;

/* Pages that are not global in the tree for global ones */
#define LOCAL_PAGES 64
#define LOCAL_PAGES_KEPT 16             /* after a flush */

typedef struct MonitorCpu {
    HvdbtCpu s;                 /* first: the host and entry.S know this one */

    CpuPage *page;
    ClockPage *clock;
    KernelPage *kernel;

    /* Where EL0 goes on: at x86 address @rip, or else at s.elr */
    bool at_boundary;
    uint64_t rip;
    uint64_t pc;                /* of the instruction which got us here */
    uint64_t last_rip;          /* of the last block which was looked up */
    bool irq_waiting, stop_wanted;
    bool shadow_running;        /* the instruction at shadow_rip is executed */
    bool stepping, step_enabled;
    uint32_t steps;             /* since the last boundary */

    /* mmu.c */
    uint64_t epoch;
    uint64_t kernel_flushed;    /* the tree for global pages */
    uint64_t global_flushed;    /* a page in all address spaces */
    bool kernel_has_1gb;        /* as in Space */
    bool global_private;        /* spaces have global pages of their own */
    uint64_t kernel_root;       /* offset of its root */
    TableList kernel_tables;
    uint32_t asid_first, asid_count, asid_next;
    uint32_t table_first, table_count, table_next, table_free;
    uint32_t leaf_first, leaf_count, leaf_next; /* see leaf_alloc() */
    uint32_t leaf_enough, leaf_hand;
    uint32_t leaf_hash_bits;
    bool share_kernel;
    uint32_t local_count, local_overflows;
    uint64_t local_overflow_time;   /* when these began to be counted */
    uint64_t local_page[LOCAL_PAGES]; /* pages there which are not global */
    uint64_t use_count;
    uint64_t code_config;       /* see code_config_check() */
    uint64_t fetched_again;     /* where EC_UNKNOWN was the last exception */
    uint64_t code_write_pc, code_write_va; /* the last one, see mmu_fault() */
    SpacePair *pair;            /* the current one */
    Space *space;
    CodeMap *map;
    FoundBlock found[FOUND_BLOCKS];
    SpacePair pairs[SPACE_PAIRS];
} MonitorCpu;

/* x18 of the monitor.  At EL0 it is another one. */
register MonitorCpu *const cpu asm("x18");

/* The slot of a vCPU: this, three page tables, and the stack */
#define KERNEL_ROOT 0x10000
_Static_assert(sizeof(MonitorCpu) <= KERNEL_ROOT, "MonitorCpu");

#define config ((const MonitorConfig *)PRIV(OFF_CONFIG))

/* entry.S */
_Noreturn void monitor_restart(void);
void monitor_call(uint64_t number);
void vectors_get(uint64_t (*to)[2]);        /* v0 to v23 */
void vectors_set(const uint64_t (*from)[2]);
void scratch_vectors_clear(void);

/* main.c: the first two are for the compiler, too */
void *memset(void *d, int v, unsigned long n);
void *memcpy(void *d, const void *s, unsigned long n);
void clear_page(void *p);

/* mmu.c */
void mmu_reset(void);
void mmu_drop_tables(void);
bool canonical(uint64_t va);
Walk mmu_walk(uint64_t va, uint32_t access, bool set_accessed);
bool mmu_walk_upper(uint64_t va, Walk *w);
bool guest_read(uint64_t va, void *to, uint32_t n, uint32_t access);
bool guest_write(uint64_t va, const void *from, uint32_t n, uint32_t access);
bool frame_is_ram(uint64_t gpa);
void mmu_fault(void);
void mmu_activate(void);
void mmu_write_cr3(uint64_t v);
void mmu_flush_all(void);
void mmu_flush_pcid(uint32_t pcid);
void mmu_flush_nonglobal(void);
void mmu_flush_page(uint64_t va);
void mmu_flush_page_of(uint32_t pcid, uint64_t va);
void mmu_fault_flush(uint64_t va);
bool frame_pin(uint32_t frame);
void frame_unpin(uint32_t frame);
uint64_t *map_memory(const CodeMap *map, uint64_t window_offset);
CodeMap *space_map(const Space *space);

/* code.c */
void code_reset(void);
void code_config_check(void);
void map_clear(CodeMap *map);
void map_mode_check(CodeMap *map);
void map_need_check(CodeMap *map, uint8_t what);
void map_check(CodeMap *map);
void map_flush_page(CodeMap *map, uint64_t va);
bool code_goto(uint64_t rip);
const BlockEntry *block_here(void);
uint64_t rip_here(void);
uint64_t rip_next(void);
uint32_t insn_kind(void);
bool insn_uses_stack(bool store);
bool insn_leave_bulk(void);
bool boundary_find(uint64_t pc, uint64_t *rip);
void code_link(void);
void code_miss(void);
void code_dead(void);

/* event.c */
uint64_t rflags_get(void);
void rflags_set(uint64_t v);
void go_to(uint64_t rip);
void shadow_set(uint64_t rip);
void selectors_publish(void);
void irq_waiting_set(bool waiting);
uint32_t irq_poll(bool acknowledge);
void raise(uint32_t vector, uint64_t rip);
void raise_error(uint32_t vector, uint32_t error, uint64_t rip);
void raise_pf(uint64_t va, uint32_t error, uint64_t rip);
void raise_access(uint64_t va, uint32_t n, uint32_t access, bool stack,
                  uint64_t rip);
void registers_truncate(void);
void scratch_clear(void);
void set_cpl(uint32_t cpl, bool compat);
_Noreturn void leave_vm(uint32_t reason, uint64_t rip, uint64_t detail);
_Noreturn void fall_back(uint64_t rip, uint64_t detail);
_Noreturn void bug(uint64_t code);
void do_int(uint32_t vector, bool int3);
void do_syscall(void);
void do_sysret(void);
void do_sysenter(void);
void do_sysexit(void);
void do_iret(void);
void do_far(void);
void events_check(void);

/* system.c */
bool descriptor_read(uint32_t sel, uint64_t *d, uint64_t rip);
void system_request(uint32_t number);
void mxcsr_set(uint32_t v);
void mxcsr_sanitize(void);
void fp_exception(void);
uint32_t mxcsr_get(void);
void fpu_trap_update(void);
void kernel_page_update(void);

/* Descriptor bits */
#define DESC_P          (1ULL << 47)
#define DESC_S          (1ULL << 44)
#define DESC_CODE       (1ULL << 43)
#define DESC_CONFORMING (1ULL << 42)    /* expand down for data */
#define DESC_RW         (1ULL << 41)
#define DESC_A          (1ULL << 40)
#define DESC_L          (1ULL << 53)
#define DESC_D          (1ULL << 54)
#define DESC_G          (1ULL << 55)

static inline uint32_t desc_dpl(uint64_t d)
{
    return d >> 45 & 3;
}

static inline uint64_t desc_base(uint64_t d)
{
    return (d >> 16 & 0xffffff) | (d >> 32 & 0xff000000);
}

static inline uint64_t desc_limit(uint64_t d)
{
    uint64_t limit = (d & 0xffff) | (d >> 32 & 0xf0000);

    return d >> 55 & 1 ? limit << 12 | 0xfff : limit;
}

static inline HvdbtSegment desc_segment(uint64_t d)
{
    return (HvdbtSegment) { desc_base(d), desc_limit(d), d >> 32 };
}

static inline bool desc_flat(uint64_t d)
{
    return !desc_base(d) && desc_limit(d) == 0xffffffff;
}

/* Whether 32-bit code can have this one in SS: flat, and not expand down */
static inline bool stack_usable(HvdbtSegment s)
{
    return !s.base && s.limit == UINT32_MAX && (s.flags & DESC_D >> 32) &&
           !(s.flags & DESC_CONFORMING >> 32);
}

#endif
