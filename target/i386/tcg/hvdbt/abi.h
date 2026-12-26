/*
 * hvdbt: layout of the VM, shared by host, translator and monitor
 *
 * Copyright (c) 2026 nfzerox
 *
 * SPDX-License-Identifier: MIT
 *
 * See docs/devel/tcg-hvdbt.rst for who may access what.  Structures here are
 * read by code on both sides, and some offsets are in emitted instructions.
 */
#ifndef HVDBT_ABI_H
#define HVDBT_ABI_H

#define HVDBT_MAX_CPUS      64
#define HVDBT_PAGE          4096

/*
 * Registers of translated code.  x0 to x15 are RAX, RCX, RDX, RBX, RSP, RBP,
 * RSI, RDI, R8 to R15.  v0 to v15 are the low halves of YMM0 to YMM15, v16 to
 * v23 the high halves of YMM0 to YMM7.  The others are in CpuPage.
 */
#define R_S0        16          /* scratch; address of a branch that misses */
#define R_S1        17          /* scratch */
#define R_PAGE      18          /* page of the current instruction */
#define R_LOOKUP    19          /* lookup table */
#define R_AD        20          /* scratch, usually an address */
#define R_PF        21          /* PF: parity of the low byte */
#define R_S2        22          /* scratch */
#define R_S3        23          /* scratch */
#define R_S4        24          /* scratch */
#define R_AF        25          /* AF: bit 4 of R_AF ^ R_PF */
#define R_RS        26          /* return stack */
#define R_GSBASE        27          /* GS base */
#define R_FSBASE        28          /* FS base */
#define R_S5        29          /* scratch */
#define R_LR        30
#define R_WINDOW    31          /* SP: HVDBT_WINDOW */
#define YMM_PINNED  8
#define V_YMM_HI    16

/*
 * The engine's memory: PRIV_SIZE bytes at PRIV_VA for EL1, at one of these
 * addresses in stage 2.  Bit 47 is set and the top bits are clear, which no
 * canonical x86 address has.
 */
#define PRIV_VA             0xf00000000000ULL
#define PRIV_SIZE           (4ULL << 30)
#define PRIV_IPA            0xe00000000ULL      /* 56 GB: fits 36 bits */
#define PRIV_IPA_LARGE      0xf000000000ULL     /* 960 GB: needs 40 bits */
/* Guest physical memory, for EL1 */
#define RAM_VA              0xf10000000000ULL
#define MAX_RAM_TOP         (256ULL << 30)

/*
 * Areas.  All are multiples of 2 MB, and each has one set of permissions for
 * EL1 and one in stage 2; the comments have the latter.
 */
#define MB(n)               ((n) * 0x100000ULL)
#define OFF_TEXT            MB(0)       /* rx: monitor */
#define OFF_TABLES          MB(2)       /* r: page tables for this memory */
#define OFF_DATA            MB(4)       /* rw: data of the monitor */
#define OFF_CONFIG          MB(6)       /* r: MonitorConfig */
#define OFF_CONST           MB(8)       /* r: constants, also for EL0 */
#define OFF_CPUS            MB(10)      /* rw: MonitorCpu and stacks */
#define CPU_SLOT            0x20000ULL
#define OFF_PAGES           MB(18)      /* rw: CpuPage and others */
#define PAGES_SLOT          0x4000ULL
#define OFF_ROOTS           MB(20)      /* rw: page table roots */
#define OFF_FRAME_FLAGS     MB(64)      /* r: a byte for each guest frame */
#define OFF_LEAF_META       MB(128)     /* rw: LeafMeta */
#define OFF_LEAF_POOL       MB(144)     /* rw: last level shadow tables */
#define OFF_RMAP_NEXT       MB(656)     /* rw: a word for each entry of them */
#define OFF_RMAP_PREV       MB(912)     /* rw: the same */
#define OFF_TABLE_POOL      MB(1168)    /* rw: other shadow tables */
#define OFF_FRAMES          MB(1424)    /* rw: frame words */
#define OFF_MAPS            MB(1936)    /* rw: CodeMap memory */
#define OFF_BLOCKS          MB(2960)    /* r: BlockEntry */
#define OFF_INSNS           MB(3024)    /* r: InsnEntry */
#define OFF_HASH            MB(3152)    /* r: HashEntry */
#define OFF_CODE            MB(3280)    /* rx: translated code */
#define CODE_BYTES          MB(128)     /* what a branch can reach */
#define OFF_END             MB(3408)

/* The code of runtime/ comes first. */
#define OFF_STUBS           OFF_CODE
#define STUBS_BYTES         MB(2)

#define LEAF_PAGES          0x20000u
#define TABLE_PAGES         0x10000u
#define BLOCKS_MAX          0x100000u
#define INSNS_MAX           0x2000000u
#define HASH_SIZE           0x200000u   /* entries, a power of two */

/* Spaces and maps of one vCPU.  Map 0 is for the kernel. */
#define SPACE_PAIRS         32
#define MAPS_PER_CPU        (2 * SPACE_PAIRS)
#define MAP_SLOT            0x40000ULL  /* 256 KB */

/*
 * What EL0 can access besides guest memory and translated code.  Each space
 * has its own pages here.
 */
#define HVDBT_WINDOW        0xf08000000000ULL
#define WINDOW_CPU          0x0000      /* rw: CpuPage */
#define WINDOW_CLOCK        0x1000      /* r: ClockPage */
#define WINDOW_KERNEL       0x2000      /* rw: KernelPage, at CPL 0 only */
#define WINDOW_RSTACK       0x4000      /* rw: return stack */
#define WINDOW_SCRATCH      0x6000      /* rw: stack for the helpers */
#define WINDOW_LOOKUP       0x20000     /* r: lookup table */
#define RSTACK_EMPTY        (WINDOW_RSTACK + HVDBT_PAGE - 16)
#define LOOKUP_BITS         13
#define LOOKUP_ENTRIES      (1 << LOOKUP_BITS)
#define LOOKUP_WAYS         4

/* OFF_FRAME_FLAGS */
#define FRAME_RAM           1           /* guest RAM, or like it */
#define FRAME_READONLY      2           /* writes are for a device */
#define FRAME_DEVICE        4           /* no code is translated from there */

/*
 * Requests of translated code: the immediate of an SVC.  The monitor checks
 * the privilege level for each.
 */
#define SVC_DEAD            1           /* entry of a block that was dropped */
#define SVC_LINK            2           /* branch in the page; offset follows */
#define SVC_MISS            3           /* branch to x16, not in the table */
#define SVC_FALLBACK        4           /* TCG runs this instruction */
#define SVC_UD              5
#define SVC_GP              6           /* #GP(0) */
#define SVC_DE              7
#define SVC_SYSCALL         8
#define SVC_SYSRET          9           /* x16: REX.W */
#define SVC_SYSENTER        10
#define SVC_SYSEXIT         11          /* x16: REX.W */
#define SVC_IRET            12          /* x16: operand size */
#define SVC_INT             13          /* x17: vector */
#define SVC_INT3            14
#define SVC_FAR             15          /* see do_far() */
#define SVC_HLT             16
#define SVC_CPUID           17
#define SVC_RDMSR           18
#define SVC_WRMSR           19
#define SVC_CLI             20
#define SVC_STI             21
#define SVC_POPF            22          /* x16: value, x17: RSP, x22: size */
#define SVC_CR_WRITE        24          /* x16: number, x17: value */
#define SVC_INVLPG          25          /* x16: address */
#define SVC_INVPCID         26          /* x16: type, x17, x22: descriptor */
#define SVC_TABLE_LOAD      27          /* x16: base, x17: limit, x22: IDT */
#define SVC_TABLE_READ      28          /* x22: IDT; x16: base, x17: limit */
#define SVC_SYSSEG_LOAD     29          /* x16: selector, x17: LDT */
#define SVC_SYSSEG_READ     30          /* x17: LDT; x16: selector */
#define SVC_SEG_LOAD        31          /* x16: segment | pop << 8, x17: sel. */
#define SVC_SEG_READ        32          /* x16: segment; x16: selector */
#define SVC_SEG_QUERY       33          /* x16: selector, x17: 0 VERR, */
                                        /* 1 VERW, 2 LAR, 3 LSL; */
                                        /* x16: ZF, x17: value */
#define SVC_IN              34          /* x16: port, x17: size; x16: value */
#define SVC_OUT             35          /* x16: port, x17: size, x22: value */
#define SVC_LDMXCSR         36          /* x16: value */
#define SVC_FXSAVE          37          /* x16: address, x22: REX.W */
#define SVC_FXRSTOR         38
#define SVC_XSAVE           39
#define SVC_XRSTOR          40
#define SVC_XSETBV          41
#define SVC_RDRAND          42          /* x16: value */
#define SVC_CLTS            43
#define SVC_COUNT           44

#define INSN_SVC(n)         (0xd4000001 | (n) << 5)
#define INSN_NOP            0xd503201f  /* the first of each block */

/* Calls of the monitor to the host: HVC with the number in x0 */
#define CALL_TRANSLATE      1   /* offset, mode, frame, 2nd frame: code */
#define CALL_WRITE_CODE     2   /* frame: 0, or WRITE_BY_TCG */
#define CALL_WRITTEN        13  /* gpa, size: by the monitor */
#define CALL_MMIO           3   /* gpa, size, write, value: value */
#define CALL_PORT           4   /* port, size, write, value: value */
#define CALL_CPUID          5   /* leaf, subleaf, cr4, xcr0: 4 values */
#define CALL_IRQ            6   /* acknowledge: vector + 1, IRQ_* */
#define CALL_HALT           7   /* returns when there may be an interrupt */
#define CALL_RANDOM         8   /* : value */
#define CALL_APIC_READ      9   /* MSR: value, valid */
#define CALL_APIC_WRITE     10  /* MSR, value: valid */
#define CALL_YIELD          11
#define CALL_EXIT           12  /* EXIT_*, rip, detail: rip */

#define WRITE_BY_TCG        1

#define IRQ_WAITING         1   /* there is an interrupt for this vCPU */
#define IRQ_STOP            2   /* QEMU wants the vCPU: EXIT_BOUNDARY */
#define IRQ_BELOW_TPR       4   /* there is one which CR8 holds back */
#define IRQ_MEMORY          8   /* the map of guest memory has changed */

#define EXIT_BOUNDARY       1
#define EXIT_FALLBACK       2
#define EXIT_TRIPLE_FAULT   3
#define EXIT_ERROR          4   /* a bug in the monitor */

/* What a block depends on besides its bytes */
#define MODE_USER           1   /* CPL 3 */
#define MODE_COMPAT         2   /* 32-bit code */
#define MODE_AVX            4   /* CR4.OSXSAVE, and AVX is on in XCR0 */
#define MODE_TSD            8   /* CR4.TSD at CPL 3 */
#define MODE_FSGSBASE       16  /* CR4.FSGSBASE */
#define MODE_BITS           5

#define NO_FRAME            0xfffffffu

#ifndef __ASSEMBLER__
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The part of the register file that is not in registers */
typedef struct CpuPage {
    int64_t df;                 /* 1 or -1 */
    /* RFLAGS without CF, PF, AF, ZF, SF, OF and DF, as CPL 3 sees them */
    uint64_t rflags;
    uint64_t mm[8];             /* significands, by physical register */
    uint16_t fp_exp[8];         /* sign and exponent of them */
    /* These four are written with one store. */
    uint8_t fp_top;
    uint8_t fp_tags;            /* bit set: register in use */
    uint16_t fsw;               /* without TOP */
    uint16_t fcw;
    uint16_t fop;
    uint16_t fcs, fds;
    uint32_t mxcsr;             /* see mxcsr_set() */
    uint64_t fip, fdp;
    uint16_t sel[6];            /* as in HvdbtCpu, for fcs and fds */
    uint64_t ymm_hi[16][2] __attribute__((aligned(16)));
} CpuPage;

typedef struct ClockPage {
    uint64_t counter_offset;    /* TSC = ns(CNTVCT + this) + tsc_offset */
    uint64_t tsc_offset;
    uint64_t tsc_aux;
} ClockPage;

/*
 * TSD, DE, PSE, PAE, MCE, PGE, PCE, OSFXSR, OSXMMEXCPT, FSGSBASE, PCIDE,
 * OSXSAVE, SMEP.  For the others see x86_tcg_hidden_features().
 */
#define ENGINE_CR4          0x1707fcULL
#define ENGINE_XCR0         7ULL            /* x87, SSE and AVX */

/* What the kernel of the guest may change without asking */
typedef struct KernelPage {
    uint64_t rflags;            /* as in CpuPage, at CPL 0; has the real IF */
    uint64_t kernel_gs_base;
    uint64_t irq_waiting;       /* STI has to call the monitor */
    uint64_t shadow_rip;        /* STI or MOV SS protects this instruction */
    uint64_t tpr;               /* CR8 */
    uint64_t irq_below_tpr;     /* a lower TPR may let an interrupt come */
    /* Copies, for reading */
    uint64_t cr0, cr2, cr3, cr4;
    uint16_t sel[6];            /* not CS and SS */
} KernelPage;

/*
 * What a segment register has besides the selector, since it was loaded.  The
 * descriptor can be another one now, or that of another process.
 */
typedef struct HvdbtSegment {
    uint32_t base;              /* those of FS and GS are in registers */
    uint32_t limit;             /* in bytes */
    uint32_t flags;             /* the high word of the descriptor */
} HvdbtSegment;

/* State of a vCPU at EL1.  The host accesses it while the vCPU is stopped. */
typedef struct HvdbtCpu {
    uint64_t x[31];             /* at EL0 */
    uint64_t elr, spsr, esr, far;
    uint64_t call[6];           /* arguments and results of a CALL_* */
    /* Valid while the vCPU is outside, and taken over when it comes back */
    uint64_t rip, rflags;
    uint64_t cr0, cr2, cr3, cr4, efer, xcr0;
    uint64_t star, lstar, cstar, sfmask;
    uint64_t sysenter_cs, sysenter_esp, sysenter_eip;
    uint64_t gdt_base, idt_base, ldt_base, tss_base;
    uint32_t gdt_limit, idt_limit, ldt_limit, tss_limit;
    uint16_t sel[6];            /* ES CS SS DS FS GS */
    HvdbtSegment seg[6];
    uint16_t tr, ldtr;
    uint32_t cpl;
    uint32_t compat;            /* 32-bit code */
    uint32_t seg_bad;           /* see segments.h */
    uint32_t irq_shadow;        /* shadow_rip was rip */
    /* An acknowledged interrupt that is not delivered yet: vector, plus 1 */
    uint32_t injecting;
    uint32_t halted;            /* out: QEMU waits for an interrupt */
    uint32_t fresh;             /* the vCPU of the host is a new one */
    uint32_t mxcsr;             /* with the exception flags, on entry */
    uint32_t index;
    /* Set by the host while the vCPU is stopped */
    uint32_t tlb_flushed;       /* TCG has flushed its TLB */
    uint32_t code_reset;        /* the code cache is empty */
    uint32_t memory_changed;    /* the map of guest memory is another one */
} HvdbtCpu;

typedef struct MonitorConfig {
    uint64_t priv_entry, ram_entry; /* of a root: tables for EL1 */
    uint64_t priv_ipa;
    uint64_t ram_top;           /* guest physical, also of mapped devices */
    uint64_t phys_mask;         /* address bits of page table entries */
    uint32_t max_cpus;
    uint32_t host_afp;          /* FEAT_AFP: FPCR.AH, NEP and FIZ */
    uint32_t intel;             /* the vendor in CPUID */
} MonitorConfig;

/* A translated block, in the order of their addresses */
typedef struct BlockEntry {
    uint32_t code;              /* words from OFF_CODE */
    uint32_t words;
    uint32_t insns;             /* index of the first InsnEntry */
    uint16_t insn_count;
    uint16_t offset;            /* in the page */
    uint32_t frame[2];
    /* The code depends on these bytes, from the start of the first page. */
    uint32_t depends_from, depends_to;
} BlockEntry;

#define MXCSR_DE            (1 << 1)
#define MXCSR_DAZ           (1 << 6)
#define MXCSR_DM            (1 << 8)
#define MXCSR_FTZ           (1 << 15)

/*
 * Whether the FPU of the host can work as this MXCSR says.  Without FEAT_AFP
 * one bit turns denormal operands and results into 0, without an exception for
 * the results.  Denormal operands raise nothing if it is clear.
 */
static inline bool hvdbt_mxcsr_supported(bool host_afp, uint32_t mxcsr)
{
    return host_afp || ((mxcsr & MXCSR_DM) &&
                        (!(mxcsr & MXCSR_DAZ) || (mxcsr & MXCSR_FTZ)));
}

/* Where an x86 instruction begins, from the start of the block */
typedef struct InsnEntry {
    uint16_t word;
    uint16_t offset : 13;
    uint16_t kind : 3;          /* INSN_* */
} InsnEntry;

#define INSN_NORMAL         0
/* Which accesses are to the stack segment, for #SS */
#define INSN_STACK          1
#define INSN_STACK_LOAD     2
#define INSN_STACK_STORE    3
#define INSN_QUIET          4   /* raises no floating point exceptions */
/*
 * Several elements of a string instruction at a time.  If one is not
 * accessible the next InsnEntry has the code to go on with one by one.
 */
#define INSN_BULK           5

/*
 * Finds a block.  An entry is written once between two resets of the cache,
 * @code last.  Only @code changes after that: to HASH_DEAD, and from that to
 * another block for the same @offset and @key.
 */
typedef struct HashEntry {
    uint64_t offset;            /* in the page */
    uint64_t key;               /* hvdbt_key() */
    uint64_t code;              /* virtual address of the block, 0: empty */
    uint64_t block;             /* index of it */
} HashEntry;
#define HASH_DEAD 1

static inline uint64_t hvdbt_key(uint32_t frame0, uint32_t frame1,
                                 uint32_t mode)
{
    return frame0 | (uint64_t)frame1 << 28 | (uint64_t)mode << 56;
}

static inline uint32_t hvdbt_hash(uint32_t offset, uint64_t key)
{
    uint64_t h = (offset ^ key * 0x9e3779b97f4a7c15ULL) * 0xd6e8feb86659fd93ULL;

    return h >> 32 & (HASH_SIZE - 1);
}

/* This bit is set in the address of 32-bit code, where it is never set. */
#define LOOKUP_COMPAT       (1ULL << 63)

typedef struct LookupEntry {
    uint64_t rip;               /* or'ed with LOOKUP_COMPAT */
    uint64_t code;
} LookupEntry;

/*
 * The first entry that is tried for an address.  The others of LOOKUP_WAYS are
 * those with other values of the lowest two bits.
 */
static inline uint32_t hvdbt_lookup_index(uint64_t rip)
{
    uint32_t crc;

    asm(".arch_extension crc\n crc32cx %w0, wzr, %x1" : "=r" (crc) : "r" (rip));
    return crc & (LOOKUP_ENTRIES - 1);
}

/* Whether nobody finds this entry at once */
static inline bool hvdbt_lookup_displaced(const LookupEntry *entry, uint32_t at)
{
    uint64_t rip = entry[at].rip;

    /* The addresses of a kernel have bit 62 set, too. */
    if (rip >> 62 == 2) {
        rip &= ~LOOKUP_COMPAT;
    }
    return hvdbt_lookup_index(rip) != at;
}

/*
 * The new entry goes to its first place, where translated code finds it at
 * once.  What was there gets another one: an old one of the new address, an
 * empty one, or one that is not the first place of what is in it.
 */
static inline void hvdbt_lookup_set(LookupEntry *entry, uint64_t tag,
                                    uint32_t index, uint64_t code)
{
    uint32_t to = index ^ 1, best = 0;

    if (entry[index].rip != tag && entry[index].code) {
        for (uint32_t i = 1; i < LOOKUP_WAYS; i++) {
            uint32_t at = index ^ i;
            uint32_t rank = entry[at].code && entry[at].rip == tag ? 3 :
                            !entry[at].code ? 2 :
                            hvdbt_lookup_displaced(entry, at) ? 1 : 0;

            if (rank > best) {
                best = rank;
                to = at;
            }
        }
        entry[to] = entry[index];
    }
    entry[index].rip = tag;
    entry[index].code = code;
}

_Static_assert(sizeof(HvdbtCpu) <= 0x1000, "HvdbtCpu");
_Static_assert(sizeof(CpuPage) <= HVDBT_PAGE, "CpuPage");
_Static_assert(sizeof(InsnEntry) == 4, "InsnEntry");
_Static_assert(sizeof(BlockEntry) == 32, "BlockEntry");
_Static_assert(OFF_END <= PRIV_SIZE, "engine memory");
_Static_assert(OFF_MAPS + HVDBT_MAX_CPUS * MAPS_PER_CPU * MAP_SLOT <=
               OFF_BLOCKS, "maps");
#endif /* !__ASSEMBLER__ */

#endif
