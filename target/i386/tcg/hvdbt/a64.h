/*
 * hvdbt: encoders for AArch64 instructions
 *
 * Copyright (c) 2026 nfzerox
 *
 * SPDX-License-Identifier: MIT
 *
 * sf is 1 for the 64-bit form.  Distances of branches are in words.
 */
#ifndef HVDBT_A64_H
#define HVDBT_A64_H

/* Where the next word goes */
extern uint32_t *tr_cc;

static inline void E(uint32_t v)
{
    *tr_cc++ = v;
}

/* Register 31 is SP, as the target only without @s. */
static inline void add_imm_sh(int sf, int sub, int s, int rd, int rn,
                              uint32_t imm, int sh12)
{
    assert(rd != XZR || s);
    E((uint32_t)sf << 31 | sub << 30 | s << 29 | 0x11u << 24 |
      (uint32_t)(sh12 & 1) << 22 | (imm & 0xfffu) << 10 | rn << 5 | rd);
}

static inline void add_imm(int sf, int sub, int s, int rd, int rn, uint32_t imm)
{
    add_imm_sh(sf, sub, s, rd, rn, imm, 0);
}

/* shift: 0 lsl, 1 lsr, 2 asr */
static inline void add_reg_sh(int sf, int sub, int s, int rd, int rn, int rm,
                              int shift, int amt)
{
    E((uint32_t)sf << 31 | sub << 30 | s << 29 | 0x0Bu << 24 | shift << 22 |
      rm << 16 | amt << 10 | rn << 5 | rd);
}

static inline void add_reg(int sf, int sub, int s, int rd, int rn, int rm,
                           int lsl)
{
    add_reg_sh(sf, sub, s, rd, rn, rm, 0, lsl);
}

static inline void adc(int sf, int sub, int s, int rd, int rn, int rm)
{
    E((uint32_t)sf << 31 | sub << 30 | s << 29 | 0x1A000000u | rm << 16 |
      rn << 5 | rd);
}

/*
 * opc: 0 and, 1 orr, 2 eor, 3 ands. n inverts rm. shift 0 lsl, 1 lsr, 2 asr,
 * 3 ror
 */
static inline void logic_sh(int sf, int opc, int n, int rd, int rn, int rm,
                            int shift, int amt)
{
    E((uint32_t)sf << 31 | opc << 29 | 0x0Au << 24 | shift << 22 | n << 21 |
      rm << 16 | amt << 10 | rn << 5 | rd);
}

static inline void logic_reg(int sf, int opc, int n, int rd, int rn, int rm)
{
    logic_sh(sf, opc, n, rd, rn, rm, 0, 0);
}

static inline void mov_reg(int sf, int rd, int rm)
{
    logic_reg(sf, 1, 0, rd, XZR, rm);
}

/*
 * opc 0 and, 1 orr, 2 eor, 3 ands; @enc is from logimm().  Register 31 as the
 * target is SP, except for ANDS.
 */
static inline void logic_imm(int sf, int opc, int rd, int rn, uint32_t enc)
{
    assert(rd != XZR || opc == 3);
    E((uint32_t)sf << 31 | opc << 29 | 0x12000000u | enc | rn << 5 | rd);
}

/* opc 0 sbfm, 1 bfm, 2 ubfm */
static inline void bitfield(int sf, int opc, int rd, int rn, int immr, int imms)
{
    E((uint32_t)sf << 31 | opc << 29 | 0x26u << 23 | sf << 22 | immr << 16 |
      imms << 10 | rn << 5 | rd);
}

static inline void lsl_imm(int sf, int rd, int rn, int n)
{
    int sz = sf ? 64 : 32;
    bitfield(sf, 2, rd, rn, (sz - n) % sz, sz - 1 - n);
}

static inline void lsr_imm(int sf, int rd, int rn, int n)
{
    bitfield(sf, 2, rd, rn, n, sf ? 63 : 31);
}

static inline void asr_imm(int sf, int rd, int rn, int n)
{
    bitfield(sf, 0, rd, rn, n, sf ? 63 : 31);
}

static inline void ubfx(int sf, int rd, int rn, int lsb, int width)
{
    bitfield(sf, 2, rd, rn, lsb, lsb + width - 1);
}

static inline void sbfx(int sf, int rd, int rn, int lsb, int width)
{
    bitfield(sf, 0, rd, rn, lsb, lsb + width - 1);
}

/* rd[lsb+width-1:lsb] = rn[width-1:0], rest of rd kept */
static inline void bfi(int sf, int rd, int rn, int lsb, int width)
{
    int sz = sf ? 64 : 32;
    bitfield(sf, 1, rd, rn, (sz - lsb) % sz, width - 1);
}

static inline void extr(int sf, int rd, int rn, int rm, int lsb)
{
    E((uint32_t)sf << 31 | 0x13800000u | (uint32_t)sf << 22 | rm << 16 |
      lsb << 10 | rn << 5 | rd);
}

/* op2 0 lsl, 1 lsr, 2 asr, 3 ror */
static inline void var_shift(int sf, int op2, int rd, int rn, int rm)
{
    E(0x1AC02000u | (uint32_t)sf << 31 | rm << 16 | op2 << 10 | rn << 5 | rd);
}

static inline void csel(int sf, int rd, int rn, int rm, int cond)
{
    E(0x1A800000u | (uint32_t)sf << 31 | rm << 16 | cond << 12 | rn << 5 | rd);
}

static inline void csinc(int sf, int rd, int rn, int rm, int cond)
{
    E(0x1A800400u | (uint32_t)sf << 31 | rm << 16 | cond << 12 | rn << 5 | rd);
}

static inline void cset(int rd, int cond)
{
    csinc(1, rd, XZR, XZR, cond ^ 1);
}

static inline void cfinv(void)
{
    E(0xD500401Fu);
}

static inline void rmif(int rn, int shift, int mask)
{
    E(0xBA000400u | shift << 15 | rn << 5 | mask);
}

static inline void setf8(int rn)
{
    E(0x3A00080Du | rn << 5);
}

static inline void setf16(int rn)
{
    E(0x3A00480Du | rn << 5);
}

static inline void axflag(void)
{
    E(0xD500405Fu);
}

static inline void mrs_nzcv(int rt)
{
    E(0xD53B4200u | rt);
}

static inline void msr_nzcv(int rt)
{
    E(0xD51B4200u | rt);
}

static inline void svc(uint32_t imm)
{
    E(0xD4000001u | imm << 5);
}

static inline void cbz(int nz, int sf, int rt, int words)
{
    E((uint32_t)sf << 31 | 0x34000000u | nz << 24 |
      ((uint32_t)words & 0x7ffff) << 5 | rt);
}

static inline void tbz(int nz, int rt, int bit, int words)
{
    E((uint32_t)(bit >> 5) << 31 | 0x36000000u | nz << 24 | (bit & 31) << 19 |
      ((uint32_t)words & 0x3fff) << 5 | rt);
}

static inline void b_cond(int cond, int words)
{
    E(0x54000000u | ((uint32_t)words & 0x7ffff) << 5 | cond);
}

static inline void b_rel(int words)
{
    E(0x14000000u | ((uint32_t)words & 0x3ffffff));
}

static inline void bl_rel(int words)
{
    E(0x94000000u | ((uint32_t)words & 0x3ffffff));
}

static inline void br(int rn)
{
    E(0xD61F0000u | rn << 5);
}

static inline void blr(int rn)
{
    E(0xD63F0000u | rn << 5);
}

static inline void ret_reg(int rn)
{
    E(0xD65F0000u | rn << 5);
}

/* pc-relative, words forward or back */
static inline void adr_words(int rd, int words)
{
    int32_t off = words * 4;
    E(0x10000000u | ((uint32_t)off & 3) << 29 |
      (((uint32_t)off >> 2) & 0x7ffff) << 5 | rd);
}

static inline void madd(int sf, int rd, int rn, int rm, int ra)
{
    E(0x1B000000u | (uint32_t)sf << 31 | rm << 16 | ra << 10 | rn << 5 | rd);
}

static inline void msub(int sf, int rd, int rn, int rm, int ra)
{
    E(0x1B008000u | (uint32_t)sf << 31 | rm << 16 | ra << 10 | rn << 5 | rd);
}

static inline void mul(int sf, int rd, int rn, int rm)
{
    madd(sf, rd, rn, rm, XZR);
}

static inline void smulh(int rd, int rn, int rm)
{
    E(0x9B407C00u | rm << 16 | rn << 5 | rd);
}

static inline void umulh(int rd, int rn, int rm)
{
    E(0x9BC07C00u | rm << 16 | rn << 5 | rd);
}

static inline void udiv(int sf, int rd, int rn, int rm)
{
    E(0x1AC00800u | (uint32_t)sf << 31 | rm << 16 | rn << 5 | rd);
}

static inline void sdiv(int sf, int rd, int rn, int rm)
{
    E(0x1AC00C00u | (uint32_t)sf << 31 | rm << 16 | rn << 5 | rd);
}

static inline void rbit(int sf, int rd, int rn)
{
    E(0x5AC00000u | (uint32_t)sf << 31 | rn << 5 | rd);
}

static inline void clz(int sf, int rd, int rn)
{
    E(0x5AC01000u | (uint32_t)sf << 31 | rn << 5 | rd);
}

static inline void rev16w(int rd, int rn)
{
    E(0x5AC00400u | rn << 5 | rd);
}

static inline void rev32(int sf, int rd, int rn)
{
    E(sf ? 0xDAC00800u | rn << 5 | rd : 0x5AC00800u | rn << 5 | rd);
}

static inline void rev64(int rd, int rn)
{
    E(0xDAC00C00u | rn << 5 | rd);
}

static inline void dmb(int opt)
{
    E(0xD50330BFu | opt << 8);
}

#endif
