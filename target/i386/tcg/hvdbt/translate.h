/*
 * hvdbt: internals of the translator
 *
 * Copyright (c) 2026 nfzerox
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef HVDBT_TRANSLATE_H
#define HVDBT_TRANSLATE_H

#include "abi.h"

#define S0    R_S0
#define S1    R_S1
#define S2    R_S2
#define S3    R_S3
#define S4    R_S4
#define S5    R_S5
#define AD    R_AD
#define RS    R_RS
#define LR    R_LR
#define XZR   31
#define V_S0  24 /* SIMD scratch: v24-v31 */
#define V_S1  25
#define V_S2  26
#define V_S3  27
#define V_MEM 30 /* memory operand of the current SSE instruction */

#include "a64.h"

/* x86 flags as tracked by liveness. */
enum {
    F_V = 1,
    F_C = 2,
    F_Z = 4,
    F_N = 8,
    F_P = 16,
    F_A = 32,
    F_ARITH = 63,
    F_NZCV = 15
};

enum {
    ALU_ADD,
    ALU_OR,
    ALU_ADC,
    ALU_SBB,
    ALU_AND,
    ALU_SUB,
    ALU_XOR,
    ALU_CMP,
    ALU_TEST
};

enum { SH_ROL, SH_ROR, SH_RCL, SH_RCR, SH_SHL, SH_SHR, SH_SAL, SH_SAR };

enum {
    BMI_ANDN,
    BMI_BLSR,
    BMI_BLSMSK,
    BMI_BLSI,
    BMI_BEXTR,
    BMI_BZHI,
    BMI_MULX,
    BMI_SHLX,
    BMI_SARX,
    BMI_SHRX,
    BMI_RORX,
    BMI_PDEP,
    BMI_PEXT
};

enum {
    OP_BAD,
    OP_NOP,
    OP_ALU,
    OP_INCDEC, /* sub: 0 inc, 1 dec */
    OP_MOV,
    OP_LEA,
    OP_MOVZX,
    OP_MOVSX,
    OP_XCHG,
    OP_XADD,
    OP_CMPXCHG,
    OP_CMPXCHG8B,
    OP_PUSH, /* reg, imm or mem */
    OP_POP,  /* reg or mem */
    OP_PUSHF,
    OP_POPF,
    OP_LEAVE,
    OP_ENTER, /* imm size, sub level */
    OP_SHIFT,
    OP_SHD, /* shld/shrd; sub 0 left, 1 right */
    OP_NEG,
    OP_NOT,
    OP_MUL,  /* one operand; sub 0 unsigned, 1 signed */
    OP_IMUL, /* two or three operand */
    OP_DIV,  /* sub 0 unsigned, 1 signed */
    OP_CMOV,
    OP_SETCC,
    OP_JCC,
    OP_JRCXZ, /* sub 0 jrcxz, 1 jecxz, 2 loop, 3 loope, 4 loopne */
    OP_JMP,
    OP_CALL,
    OP_JMPI,
    OP_CALLI,
    OP_RET, /* imm: extra pop */
    OP_BT,  /* sub 0 bt, 1 bts, 2 btr, 3 btc */
    OP_BSF,
    OP_BSR,
    OP_TZCNT,
    OP_LZCNT,
    OP_POPCNT,
    OP_CRC32,
    OP_BSWAP,
    OP_CBW, /* cbw, cwde, cdqe per size */
    OP_CWD, /* cwd, cdq, cqo per size */
    OP_LAHF,
    OP_SAHF,
    OP_CMC,
    OP_CLC,
    OP_STC,
    OP_CLD,
    OP_STD,
    OP_STRING, /* sub: 0 movs, 1 cmps, 2 stos, 3 lods, 4 scas */
    OP_XLAT,
    OP_MOVBE,
    OP_FENCE, /* sub 0 mfence, 1 sfence, 2 lfence */
    OP_PREFETCH,
    OP_CLFLUSH,
    OP_SSE,
    OP_UD,
    OP_LDMXCSR,
    OP_STMXCSR,
    /*
     * sub: low three bits of the escape byte, 8 for fwait. opc: the modrm
     * byte
     */
    OP_X87,
    OP_PUSHA, /* sub 0 pushad, 1 popad */
    OP_BMI,   /* VEX-encoded BMI1/BMI2 integer ops (sub: BMI_*) */
    OP_VEX,   /* VEX-encoded AVX/AVX2/FMA ops */
    /* Those of emit-system.c */
    OP_SYSTEM_FIRST,
    OP_SYSCALL = OP_SYSTEM_FIRST,
    OP_SYSRET,
    OP_IRET,
    OP_INT,
    OP_INT3,
    OP_HLT,
    OP_CPUID,
    OP_RDTSC,
    OP_RDTSCP,
    OP_RDMSR,
    OP_WRMSR,
    OP_CLI,
    OP_STI,
    OP_MOV_CR, /* to_reg: read */
    OP_MOV_DR,
    OP_INVLPG,
    OP_INVPCID,
    OP_WBINVD,
    OP_CLTS,
    OP_LGDT, /* sub 0 lgdt, 1 lidt, 2 sgdt, 3 sidt */
    OP_LTR, /* sub 0 ltr, 1 str, 2 lldt, 3 sldt, 4 verr, 5 verw, 6 lar, 7 lsl */
    OP_MOV_SEG, /* to_reg: read segment into reg */
    OP_IN,
    OP_OUT,
    OP_SWAPGS,
    OP_FXSAVE,
    OP_FXRSTOR,
    OP_FSGSBASE, /* sub: 0 rdfsbase, 1 rdgsbase, 2 wrfsbase, 3 wrgsbase */
    OP_SYSENTER,
    OP_SYSEXIT,
    /*
     * sub 0 retf, 1 call, 2 jmp. has_imm: direct, imm the offset, disp the
     * selector
     */
    OP_FAR,
    OP_XSAVE, /* xsave / xsaveopt */
    OP_XRSTOR,
    OP_RDRAND,
    OP_RDPID,
    OP_XGETBV,
    OP_XSETBV,
};

typedef struct {
    uint8_t op, sz, srcsz, sub, cc, rm, reg, base, index, scale;
    uint8_t reads, writes; /* flag liveness */
    uint8_t seg;           /* 0 none, 1 fs, 2 gs */
    uint8_t rep;           /* 0 none, 0xF2, 0xF3 */
    uint8_t pfx;           /* SSE mandatory prefix: 0 none, 0x66, 0xF2, 0xF3 */
    uint8_t opc;           /* SSE/VEX: opcode byte */
    /*
     * VEX non-destructive source register (0..15) and map (1=0F, 2=0F38,
     * 3=0F3A)
     */
    uint8_t vvvv, vex_map;
    bool rm_reg, to_reg, has_imm, by_cl, lock, addr32, addr16, pop_seg, riprel,
        no_base, no_index, high_reg, high_rm, memop;
    bool vex_l, vex_w; /* VEX.L (0=128-bit, 1=256-bit) and VEX.W */
    bool unary;        /* VEX.vvvv is not used */
    int64_t disp, imm;
    uint64_t rip, next, target; /* relative to the page */
    /* OP_BAD: the bytes go on in a page the translator does not have */
    bool fetch_fault;
} Insn;

extern const signed char x86_to_arm_cc[16];
extern const uint8_t cc_reads[16];

/*
 * Reads up to n guest bytes at va. Returns the count readable: the
 * translator may not have the next page.
 */
int tr_fetch(uint64_t va, uint8_t *out, int n);
void x86_decode(uint64_t rip, Insn *in);
bool insn_is_terminator(const Insn *in);

/* ---- The block being built ---- */
extern uint32_t tr_mode; /* MODE_* */
#define tr_user   (tr_mode & MODE_USER)
#define tr_compat (!!(tr_mode & MODE_COMPAT)) /* 32-bit user code */
extern bool tr_has_tzcnt; /* the guest's CPU has BMI1 and ABM */
extern bool tr_has_afp;   /* FPCR.AH and FPCR.NEP work, see emit-sse.c */

void movimm(int rd, uint64_t v);
void emit_check_fpu(void);
bool logimm(uint64_t v, int sf, uint32_t *out);
void and_imm_w(int rd, int rn, uint32_t imm);

/* Addressing. */
typedef struct {
    int base, index, shift;
    int64_t imm;
    bool reg_form;
} Addr;

Addr addr_prepare(const Insn *in, int access);
/* Leaves the effective address in AD (or returns a reg holding it). */
int addr_reg(const Insn *in);
/*
 * opc: 0 store, 1 load, 2 signed load to 64, 3 signed load to 32. sz
 * 1,2,4,8.
 */
void ldst(int opc, int sz, int rt, Addr a);

static inline int log2sz(int sz)
{
    return sz == 8 ? 3 : sz == 4 ? 2 : sz == 2 ? 1 : 0;
}

/* A field of CpuPage, ClockPage or KernelPage */
#define CPU_FIELD(field)                                                       \
    ((Addr){ .base = R_WINDOW, .imm = WINDOW_CPU + offsetof(CpuPage, field) })
#define CLOCK_FIELD(field)                                                     \
    ((Addr){ .base = R_WINDOW,                                                 \
             .imm = WINDOW_CLOCK + offsetof(ClockPage, field) })
#define KERNEL_FIELD(field)                                                    \
    ((Addr){ .base = R_WINDOW,                                                 \
             .imm = WINDOW_KERNEL + offsetof(KernelPage, field) })

/* Exact load/store of guest GPRs (handles ah..bh). */
int gpr_read(int reg, int sz, bool high, int scratch);
void gpr_write(int reg, int sz, bool high, int src);

/* rd = 1 if PF set, from R_PF. Clobbers S4 and S5 unless rd is one of them. */
void emit_parity(int rd);
void emit_stack_move(int64_t delta); /* RSP += delta, or ESP in 32-bit code */
void emit_push_reg(int sz, int reg); /* a push of a register other than RSP */
void emit_fallback(void);            /* TCG runs the instruction */
/* a request that needs the address of the next instruction */
void svc_next(uint32_t number, const Insn *in);
/*
 * Addresses of code are relative to the page of the block, as all the fields
 * of Insn are: rd = that address
 */
void emit_address(int rd, uint64_t offset);

/*
 * Forward branches: patch(site) makes the branch at site go to the current
 * position.
 */
void patch(uint32_t *site);

/* Code in runtime/, at these distances from OFF_STUBS */
enum {
    HELPER_SHIFT = 0x00,
    HELPER_DOUBLE_SHIFT = 0x20,
    HELPER_DIV = 0x40,
    HELPER_STRING_COMPARE = 0x60,
    HELPER_X87 = 0x80,
    STUB_FLAGS = 0x100,
    STUB_SAHF = 0x180,
    STUB_LOOKUP = 0x1c0,
    STUB_LOOKUP_COMPAT = 0x220,
};

void call_stub(uint32_t offset);
/*
 * Another place in the current instruction where all registers are exact, so
 * that an interrupt can be taken there.
 */
void mark_boundary(uint32_t kind);           /* INSN_* */

void emit_int(const Insn *in, int live); /* every non-control x86 op */
void emit_sse(const Insn *in, int live); /* OP_SSE, ldmxcsr, stmxcsr */
/* emit-sse.c: the 16-byte alignments a block has checked */
void tr_alignment_forget(void);
bool tr_alignment_keeps(const Insn *in);
void emit_vex(const Insn *in, int live); /* OP_VEX (AVX/AVX2/FMA3) */
void emit_x87(const Insn *in);           /* OP_X87 */
void emit_system(const Insn *in); /* emit-system.c: requests to the monitor */

#endif
