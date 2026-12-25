/*
 * hvdbt: x86 integer instructions
 *
 * Copyright (c) 2026 nfzerox
 *
 * SPDX-License-Identifier: MIT
 */
#include "qemu/osdep.h"
#include "translate.h"

/* ---- basics ---- */
void movimm(int rd, uint64_t v)
{
    int zeros = 0, ones = 0;
    for (int i = 0; i < 4; i++) {
        uint32_t h = (v >> (i * 16)) & 0xffff;
        zeros += h == 0;
        ones += h == 0xffff;
    }
    if (zeros == 4) {
        mov_reg(1, rd, XZR);
        return;
    }
    if (zeros < 3 && ones < 3) {
        uint32_t enc;
        if (logimm(v, 1, &enc)) {
            logic_imm(1, 1, rd, XZR, enc);
            return;
        }
    }
    bool inv = ones > zeros, first = true;
    for (int i = 0; i < 4; i++) {
        uint32_t h = (v >> (i * 16)) & 0xffff;
        if (h == (inv ? 0xffffu : 0)) {
            continue;
        }
        if (first) {
            E((inv ? 0x92800000u : 0xD2800000u) | i << 21 |
              (inv ? ~h & 0xffff : h) << 5 | rd);
        } else {
            E(0xF2800000u | i << 21 | h << 5 | rd);
        }
        first = false;
    }
    if (first) {
        E(0x92800000u | rd); /* all ones */
    }
}

bool logimm(uint64_t v, int sf, uint32_t *out)
{
    if (!sf) {
        v = (v & 0xffffffffULL) | (v << 32);
    }
    if (v == 0 || v == ~0ULL) {
        return false;
    }
    int size = 64;
    while (size > 2) {
        int half = size / 2;
        uint64_t mask = (1ULL << half) - 1;
        if ((v & mask) != ((v >> half) & mask)) {
            break;
        }
        size = half;
    }
    uint64_t mask = size == 64 ? ~0ULL : (1ULL << size) - 1, elt = v & mask;
    for (int r = 0; r < size; r++) {
        uint64_t rot = r ? ((elt >> r) | (elt << (size - r))) & mask : elt;
        if ((rot & (rot + 1)) == 0) {
            int ones = __builtin_popcountll(rot), immr = (size - r) % size;
            int imms = ((~(size * 2 - 1)) & 0x3f) | (ones - 1);
            *out = (size == 64) << 22 | immr << 16 | imms << 10;
            return true;
        }
    }
    return false;
}

/* @imm has to be one that logimm() can do. */
void and_imm_w(int rd, int rn, uint32_t imm)
{
    uint32_t enc;
    logimm(imm, 0, &enc);
    logic_imm(0, 0, rd, rn, enc);
}

static void add_disp(int sf, int rd, int rn, int64_t disp)
{
    if (disp > 0 && disp < 4096) {
        add_imm(sf, 0, 0, rd, rn, (uint32_t)disp);
    } else if (disp < 0 && disp > -4096) {
        add_imm(sf, 1, 0, rd, rn, (uint32_t)-disp);
    } else if (disp > 0 && disp < (1LL << 24)) {
        uint32_t d = (uint32_t)disp;
        add_imm_sh(sf, 0, 0, rd, rn, d >> 12, 1);
        if (d & 0xfffu) {
            add_imm(sf, 0, 0, rd, rd, d & 0xfffu);
        }
    } else if (disp < 0 && disp > -(1LL << 24)) {
        uint32_t d = (uint32_t)(-disp);
        add_imm_sh(sf, 1, 0, rd, rn, d >> 12, 1);
        if (d & 0xfffu) {
            add_imm(sf, 1, 0, rd, rd, d & 0xfffu);
        }
    } else {
        movimm(S4, (uint64_t)disp);
        add_reg(sf, 0, 0, rd, rn, S4, 0);
    }
}

int addr_reg(const Insn *in)
{
    int cur = XZR;
    int segr = in->seg == 1 ? R_FSBASE : in->seg == 2 ? R_GSBASE : -1;
    /*
     * 32-bit code's sums wrap at 4 GB, and its registers already have clear
     * top halves
     */
    int sf = !tr_compat;
    if (in->riprel) {
        emit_address(AD, in->next + in->disp);
        cur = AD;
    } else {
        if (!in->no_base) {
            cur = in->base;
        }
        if (!in->no_index) {
            add_reg(sf, 0, 0, AD, cur, in->index, in->scale);
            cur = AD;
        }
        if (in->disp) {
            if (cur == XZR) {
                movimm(AD, tr_compat ? (uint32_t)in->disp : (uint64_t)in->disp);
            } else {
                add_disp(sf, AD, cur, in->disp);
            }
            cur = AD;
        }
    }
    if (in->addr16) {
        ubfx(0, AD, cur, 0, 16);
        cur = AD;
    } else if (in->addr32 && !tr_compat) {
        mov_reg(0, AD, cur);
        cur = AD;
    }
    if (segr >= 0) {
        add_reg(sf, 0, 0, AD, cur, segr, 0);
        cur = AD;
    }
    if (cur == XZR) { /* address 0: x31 as a base would be SP */
        mov_reg(1, AD, XZR);
        cur = AD;
    }
    return cur;
}

Addr addr_prepare(const Insn *in, int access)
{
    Addr a = { 0 };
    int segr = in->seg == 1 ? R_FSBASE : in->seg == 2 ? R_GSBASE : -1;
    if (in->addr32 || in->riprel) {
        a.base = addr_reg(in);
        return a;
    }
    if (segr >= 0) {
        if (in->no_base && in->no_index) {
            a.base = segr;
            a.imm = in->disp;
            return a;
        }
        if (in->no_index) {
            add_reg(1, 0, 0, AD, in->base, segr, 0);
            a.base = AD;
            a.imm = in->disp;
            return a;
        }
        a.base = addr_reg(in);
        return a;
    }
    if (in->no_base && in->no_index) {
        movimm(AD, (uint64_t)in->disp);
        a.base = AD;
        return a;
    }
    if (in->no_base) {
        add_reg(1, 0, 0, AD, XZR, in->index, in->scale);
        a.base = AD;
        a.imm = in->disp;
        return a;
    }
    if (in->no_index) {
        a.base = in->base;
        a.imm = in->disp;
        return a;
    }
    if (!in->disp && (in->scale == 0 || in->scale == log2sz(access))) {
        a.base = in->base;
        a.index = in->index;
        a.shift = in->scale;
        a.reg_form = true;
        return a;
    }
    add_reg(1, 0, 0, AD, in->base, in->index, in->scale);
    a.base = AD;
    a.imm = in->disp;
    return a;
}

void ldst(int opc, int sz, int rt, Addr a)
{
    uint32_t s = log2sz(sz);
    if (a.reg_form) {
        E(s << 30 | 0x38200800u | opc << 22 | a.index << 16 | 3u << 13 |
          (a.shift ? 1u : 0) << 12 | a.base << 5 | rt);
    } else if (a.imm >= 0 && !(a.imm & (sz - 1)) && (a.imm >> s) < 4096) {
        E(s << 30 | 0x39000000u | opc << 22 | (uint32_t)(a.imm >> s) << 10 |
          a.base << 5 | rt);
    } else if (a.imm >= -256 && a.imm < 256) {
        E(s << 30 | 0x38000000u | opc << 22 | ((uint32_t)a.imm & 0x1ff) << 12 |
          a.base << 5 | rt);
    } else {
        movimm(S4, (uint64_t)a.imm);
        E(s << 30 | 0x38200800u | opc << 22 | S4 << 16 | 3u << 13 |
          a.base << 5 | rt);
    }
}

int gpr_read(int reg, int sz, bool high, int scratch)
{
    if (sz == 1 && high) {
        ubfx(0, scratch, reg - 4, 8, 8);
        return scratch;
    }
    return reg;
}

void gpr_write(int reg, int sz, bool high, int src)
{
    if (sz == 8) {
        if (reg != src) {
            mov_reg(1, reg, src);
        }
    } else if (sz == 4) {
        mov_reg(0, reg, src);
    } else if (sz == 2) {
        bfi(1, reg, src, 0, 16);
    } else if (high) {
        bfi(1, reg - 4, src, 8, 8);
    } else {
        bfi(1, reg, src, 0, 8);
    }
}

void emit_parity(int rd)
{
    logic_sh(0, 2, 0, S5, R_PF, R_PF, 1, 4);
    and_imm_w(S5, S5, 0xf);
    movimm(rd, 0x9669);
    var_shift(0, 1, rd, rd, S5);
    and_imm_w(rd, rd, 1);
}

static void uext(int rd, int rn, int sz)
{ /* zero-extend to the operand size */
    if (sz == 8) {
        if (rd != rn) {
            mov_reg(1, rd, rn);
        }
    } else if (sz == 4) {
        mov_reg(0, rd, rn);
    } else {
        ubfx(0, rd, rn, 0, sz * 8);
    }
}

static void sext64(int rd, int rn, int sz)
{
    if (sz == 8) {
        if (rd != rn) {
            mov_reg(1, rd, rn);
        }
    } else {
        sbfx(1, rd, rn, 0, sz * 8);
    }
}

/* Atomics. op: 0 add, 1 clr, 2 eor, 3 set; 8 is swp. */
static void lse(int op, int sz, int rs, int rt, int rn)
{
    uint32_t s = log2sz(sz);
    E(s << 30 | 0x38E00000u | (op & 7) << 12 | (op == 8 ? 0x8000u : 0) |
      rs << 16 | rn << 5 | rt);
}

/*
 * The load of a loop which ends with casal().  A page that is not accessible
 * has to be reported as if it was written to, as for other atomic accesses.
 */
static void load_for_cas(int sz, int rt, int rn)
{
    lse(0, sz, XZR, rt, rn);
}

static void casal(int sz, int rs, int rt, int rn)
{
    E((uint32_t)log2sz(sz) << 30 | 0x08E0FC00u | rs << 16 | rn << 5 | rt);
}

/* ---- ALU ---- */
static void alu_value(int alu, int sz, int rd, int a, int b)
{
    int sf = sz == 8;
    switch (alu) {
    case ALU_ADD:
        add_reg(sf, 0, 0, rd, a, b, 0);
        break;
    case ALU_SUB:
    case ALU_CMP:
        add_reg(sf, 1, 0, rd, a, b, 0);
        break;
    case ALU_AND:
    case ALU_TEST:
        logic_reg(sf, 0, 0, rd, a, b);
        break;
    case ALU_OR:
        logic_reg(sf, 1, 0, rd, a, b);
        break;
    case ALU_XOR:
        logic_reg(sf, 2, 0, rd, a, b);
        break;
    /* NZCV must survive: flags are computed after the store */
    case ALU_ADC:
        cset(S4, 3);
        add_reg(sf, 0, 0, rd, a, b, 0);
        add_reg(sf, 0, 0, rd, rd, S4, 0);
        break;
    case ALU_SBB:
        adc(sf, 1, 0, rd, a, b);
        break;
    }
}

/*
 * Sets flags for a op b; r holds the value (needed for PF and for or/xor).
 * Uses S3, S4, S5, AD.
 */
static void alu_flags(int alu, int sz, int live, int a, int b, int r)
{
    if (!live) {
        return;
    }
    int sf = sz == 8, narrow = sz < 4, k = 32 - sz * 8;
    bool arith = alu == ALU_ADD || alu == ALU_SUB || alu == ALU_CMP ||
                 alu == ALU_ADC || alu == ALU_SBB;
    if (arith && (live & F_A)) {
        logic_reg(1, 2, 0, R_AF, a, b);
    }
    if (alu == ALU_ADD || alu == ALU_SUB || alu == ALU_CMP) {
        bool sub = alu != ALU_ADD;
        if (narrow) {
            lsl_imm(0, S5, a, k);
            add_reg(0, sub, 1, XZR, S5, b, k);
        } else {
            add_reg(sf, sub, 1, XZR, a, b, 0);
        }
        if (!sub && (live & F_C)) {
            cfinv();
        }
    } else if (alu == ALU_ADC || alu == ALU_SBB) {
        bool sub = alu == ALU_SBB;
        if (!narrow) {
            if (!sub) {
                cfinv();
            }
            adc(sf, sub, 1, XZR, a, b);
            if (!sub && (live & F_C)) {
                cfinv();
            }
        } else {
            /*
             * CF. AD is free here: any store already happened, and a or b
             * may be S3 (a high byte)
             */
            cset(S4, 3);
            sext64(S5, a, sz);
            sext64(AD, b, sz);
            add_reg(1, sub, 0, S5, S5, AD, 0);
            add_reg(1, sub, 0, S5, S5, S4, 0);
            if (sz == 1) {
                setf8(S5);
            } else {
                setf16(S5);
            }
            uext(S5, a, sz);
            uext(AD, b, sz);
            add_reg(1, sub, 0, S5, S5, AD, 0);
            add_reg(1, sub, 0, S5, S5, S4, 0);
            /* canonical C is the inverse of carry or borrow */
            logic_reg(1, 1, 1, S5, XZR, S5);
            rmif(S5, (sz * 8 - 1) & 63, 2);
        }
    } else { /* logic: C=0 in x86 terms, V=0 */
        if (narrow) {
            if (alu == ALU_AND || alu == ALU_TEST) {
                lsl_imm(0, S5, a, k);
                logic_sh(0, 3, 0, XZR, S5, b, 0, k);
            } else {
                lsl_imm(0, S5, r, k);
                logic_reg(0, 3, 0, XZR, S5, S5);
            }
        } else if (alu == ALU_AND || alu == ALU_TEST) {
            logic_reg(sf, 3, 0, XZR, a, b);
        } else {
            logic_reg(sf, 3, 0, XZR, r, r);
        }
        if (live & F_C) {
            cfinv();
        }
    }
    if (!arith && (live & F_A)) {
        mov_reg(0, R_AF, r);
    }
    if (live & F_P) {
        mov_reg(0, R_PF, r);
    }
}

static int imm_to(const Insn *in, int scratch)
{
    uint64_t v = (uint64_t)in->imm;
    if (in->sz == 4) {
        v &= 0xffffffffULL;
    } else if (in->sz == 2) {
        v &= 0xffff;
    } else if (in->sz == 1) {
        v &= 0xff;
    }
    if (!v) {
        return XZR;
    }
    movimm(scratch, v);
    return scratch;
}

/*
 * lock-prefixed ALU, memory destination. Value is computed without touching
 * NZCV; flags follow the atomic.
 */
static void emit_lock_alu(const Insn *in, int live)
{
    int alu = in->sub, sz = in->sz;
    int src =
        in->has_imm ? imm_to(in, S1) : gpr_read(in->reg, sz, in->high_reg, S1);
    int addr = addr_reg(in);
    int r = S2;
    switch (alu) {
    case ALU_ADD:
        lse(0, sz, src, S0, addr);
        break;
    case ALU_SUB:
        add_reg(1, 1, 0, S3, XZR, src, 0);
        lse(0, sz, S3, S0, addr);
        break;
    case ALU_AND:
        logic_reg(1, 1, 1, S3, XZR, src);
        lse(1, sz, S3, S0, addr);
        break;
    case ALU_XOR:
        lse(2, sz, src, S0, addr);
        break;
    case ALU_OR:
        lse(3, sz, src, S0, addr);
        break;
    /*
     * adc, sbb: compare and swap loop; C is read inside and NZCV stays
     * put until the swap lands
     */
    default: {
        uint32_t *head = tr_cc;
        load_for_cas(sz, S0, addr);
        alu_value(alu, sz, r, S0, src);
        mov_reg(1, S3, S0);
        casal(sz, S3, r, addr);
        logic_reg(1, 2, 0, S3, S3, S0);
        cbz(1, 1, S3, (int)(head - tr_cc));
    }
    }
    if ((live & F_P) || alu == ALU_OR || alu == ALU_XOR) {
        if (alu != ALU_ADC && alu != ALU_SBB) {
            alu_value(alu, sz, r, S0, src);
        }
    }
    alu_flags(alu, sz, live, S0, src, r);
}

static void emit_alu(const Insn *in, int live)
{
    if (in->lock) {
        emit_lock_alu(in, live);
        return;
    }
    int sz = in->sz, sf = sz == 8, alu = in->sub;
    bool narrow = sz < 4, wb = alu != ALU_CMP && alu != ALU_TEST;
    bool mem = !in->rm_reg;
    Addr a = { 0 };
    if (mem) {
        a = addr_prepare(in, sz);
        ldst(1, sz, S0, a);
    }
    int dst, src = XZR;
    bool use_imm = false;
    if (in->to_reg) {
        dst = gpr_read(in->reg, sz, in->high_reg, S3);
        src = mem ? S0 : gpr_read(in->rm, sz, in->high_rm, S1);
    } else {
        dst = mem ? S0 : gpr_read(in->rm, sz, in->high_rm, S3);
        if (in->has_imm) {
            use_imm = true;
        } else {
            src = gpr_read(in->reg, sz, in->high_reg, S1);
        }
    }
    bool dst_is_reg = in->to_reg || !mem;
    int dst_gpr = in->to_reg ? in->reg : in->rm;
    bool dst_high = in->to_reg ? in->high_reg : in->high_rm;

    /*
     * Fast path for narrow (8/16-bit) CMP and TEST when only flags
     * computable directly on zero-extended 32-bit values are live (covers
     * nearly all boolean / byte-tag / bitmask checks: `cmp byte [mem], imm;
     * je/jne/jb/ja`, `test al, al; je/jne`, `test byte [mem], imm; je/jne`).
     */
    if (narrow && !wb) {
        if (!live) {
            /*
             * dead compare/test (memory load already ran for fault
             * precision)
             */
            return;
        }
        uint32_t mask = sz == 1 ? 0xffu : 0xffffu;
        if (alu == ALU_TEST && !(live & (F_N | F_P | F_A))) {
            /*
             * ARM64 ANDS/TST sets Z=(res==0), C=0, V=0. x86 TEST clears CF
             * (canonical C=1) and OF (V=0).
             */
            if (use_imm) {
                uint32_t uimm = (uint32_t)in->imm & mask;
                uint32_t enc;
                if (uimm == 0) {
                    logic_reg(0, 3, 0, XZR, XZR, XZR);
                    if (live & F_C) {
                        cfinv();
                    }
                    return;
                }
                if (logimm(uimm, 0, &enc)) {
                    /*
                     * Upper bits of dst are masked out by uimm (which only
                     * has bits in 0..sz*8-1).
                     */
                    /* tst w_dst, #uimm */
                    logic_imm(0, 3, XZR, dst, enc);
                    if (live & F_C) {
                        cfinv();
                    }
                    return;
                }
            } else if (dst == src) {
                uint32_t enc;
                if (logimm(mask, 0, &enc)) {
                    /* tst w_dst, #0xff / #0xffff */
                    logic_imm(0, 3, XZR, dst, enc);
                    if (live & F_C) {
                        cfinv();
                    }
                    return;
                }
            } else if (mem) {
                /*
                 * ldst(1, 1/2, S0, a) already zero-extended S0 to 32 bits,
                 * so upper bits of dst & src are 0.
                 */
                logic_reg(0, 3, 0, XZR, dst, src);
                if (live & F_C) {
                    cfinv();
                }
                return;
            }
        } else if (alu == ALU_CMP && use_imm &&
                   !(live & (F_N | F_V | F_P | F_A))) {
            /*
             * For zero-extended unsigned 8/16-bit operands a, b in
             * [0..mask]: 32-bit `subs wzr, a, b` sets exact Z=(a==b) and
             * C=(a>=b)=!CF_x86.
             */
            uint32_t uimm = (uint32_t)in->imm & mask;
            if (uimm < 4096) {
                int z_dst = dst;
                if (!mem && !dst_high) {
                    and_imm_w(S0, dst, mask);
                    z_dst = S0;
                }
                add_imm(0, 1, 1, XZR, z_dst, uimm); /* cmp w_zdst, #uimm */
                return;
            }
        }
    }

    /* Fast path: 32/64-bit, no store. One flag-setting ALU instruction. */
    if (!narrow && (dst_is_reg || !wb)) {
        int rd = !wb ? XZR : dst_gpr;
        bool sets = live != 0;
        bool arith = alu == ALU_ADD || alu == ALU_SUB || alu == ALU_CMP;
        int64_t imm = (uint64_t)in->imm;
        if (rd == XZR && !sets) {
            return;                             /* CMP or TEST for nobody */
        }
        if (sz == 4) {
            imm &= 0xffffffffLL;
        }
        if (use_imm && arith) {
            bool sub = alu != ALU_ADD;
            int64_t simm =
                (sz == 4) ? (int64_t)(int32_t)in->imm : (int64_t)in->imm;
            bool neg = simm < 0;
            uint64_t mag = neg ? (0ULL - (uint64_t)simm) : (uint64_t)simm;
            int sh12 = -1;
            uint32_t imm12 = 0;
            if (mag < 4096) {
                sh12 = 0;
                imm12 = (uint32_t)mag;
            } else if ((mag & 0xfffULL) == 0 && (mag >> 12) < 4096) {
                sh12 = 1;
                imm12 = (uint32_t)(mag >> 12);
            }
            if (sh12 >= 0) {
                bool arm_sub = neg ? !sub : sub;
                if (live & F_A) {
                    /* Lazy AF observes only bit 4 of (R_AF ^ R_PF). */
                    uint32_t enc;
                    if (logimm((uint64_t)imm & 0x10, 1, &enc)) {
                        E(0xD2000000u | enc | dst << 5 | R_AF);
                    } else {
                        mov_reg(1, R_AF, dst);
                    }
                }
                /* compare whose result feeds PF */
                if ((live & F_P) && rd == XZR) {
                    add_imm_sh(sf, arm_sub, 1, S2, dst, imm12, sh12);
                    rd = S2;
                } else {
                    add_imm_sh(sf, arm_sub, sets, rd, dst, imm12, sh12);
                }
                if (live & F_P) {
                    mov_reg(0, R_PF, rd);
                }
                if (!sub && (live & F_C)) {
                    cfinv();
                }
                return;
            }
        }
        if (use_imm && !arith && alu != ALU_ADC && alu != ALU_SBB) {
            uint32_t enc;
            if (logimm((uint64_t)imm, sf, &enc)) {
                uint32_t opc = alu == ALU_OR    ? 1
                               : alu == ALU_XOR ? 2
                               : sets           ? 3
                                                : 0;
                int d = rd == XZR ? (live & F_P ? S2 : XZR) : rd;
                logic_imm(sf, opc, d, dst, enc);
                if (sets && (alu == ALU_OR || alu == ALU_XOR)) {
                    logic_reg(sf, 3, 0, XZR, d, d);
                }
                if (live & F_A) {
                    mov_reg(0, R_AF, d);
                }
                if (live & F_P) {
                    mov_reg(0, R_PF, d);
                }
                if (live & F_C) {
                    cfinv();
                }
                return;
            }
        }
        if (use_imm) {
            src = imm_to(in, S1);
        }
        if (alu == ALU_XOR && dst == src && dst_is_reg && !mem && !live) {
            mov_reg(sf, rd, XZR);
            return;
        }
        if (arith || alu == ALU_ADC || alu == ALU_SBB) {
            if (live & F_A) {
                logic_reg(1, 2, 0, R_AF, dst, src);
            }
            int d = rd == XZR ? (live & F_P ? S2 : XZR) : rd;
            if (alu == ALU_ADC) {
                cfinv();
                adc(sf, 0, sets, d, dst, src);
                if (live & F_C) {
                    cfinv();
                }
            } else if (alu == ALU_SBB) {
                adc(sf, 1, sets, d, dst, src);
            } else {
                add_reg(sf, alu != ALU_ADD, sets, d, dst, src, 0);
                if (alu == ALU_ADD && (live & F_C)) {
                    cfinv();
                }
            }
            if (live & F_P) {
                mov_reg(0, R_PF, d);
            }
            return;
        }
        int d = rd == XZR ? (live & F_P ? S2 : XZR) : rd;
        if (alu == ALU_AND || alu == ALU_TEST) {
            logic_reg(sf, sets ? 3 : 0, 0, d, dst, src);
        } else {
            logic_reg(sf, alu == ALU_OR ? 1 : 2, 0, d, dst, src);
            if (sets) {
                logic_reg(sf, 3, 0, XZR, d, d);
            }
        }
        if (live & F_A) {
            mov_reg(0, R_AF, d);
        }
        if (live & F_P) {
            mov_reg(0, R_PF, d);
        }
        if (live & F_C) {
            cfinv();
        }
        return;
    }

    /*
     * Fast path: dead-flags memory or narrow-register RMW with immediate
     * (`add/sub/and/or/xor dst, imm`).
     */
    if (!live && use_imm && wb) {
        if (alu == ALU_ADD || alu == ALU_SUB) {
            bool sub = alu == ALU_SUB;
            int64_t simm = sz == 1   ? (int64_t)(int8_t)in->imm
                           : sz == 2 ? (int64_t)(int16_t)in->imm
                           : sz == 4 ? (int64_t)(int32_t)in->imm
                                     : (int64_t)in->imm;
            bool neg = simm < 0;
            uint64_t mag = neg ? (0ULL - (uint64_t)simm) : (uint64_t)simm;
            int sh12 = -1;
            uint32_t imm12 = 0;
            if (mag < 4096) {
                sh12 = 0;
                imm12 = (uint32_t)mag;
            } else if (!narrow && (mag & 0xfffULL) == 0 && (mag >> 12) < 4096) {
                sh12 = 1;
                imm12 = (uint32_t)(mag >> 12);
            }
            if (sh12 >= 0) {
                add_imm_sh(sf, neg ? !sub : sub, 0, S2, dst, imm12, sh12);
                if (!dst_is_reg) {
                    ldst(0, sz, S2, a);
                } else {
                    gpr_write(dst_gpr, sz, dst_high, S2);
                }
                return;
            }
        } else if (alu == ALU_AND || alu == ALU_OR || alu == ALU_XOR) {
            uint64_t uimm = (uint64_t)in->imm;
            if (sz == 1) {
                uimm &= 0xffULL;
            } else if (sz == 2) {
                uimm &= 0xffffULL;
            } else if (sz == 4) {
                uimm &= 0xffffffffULL;
            }
            uint32_t enc;
            if (logimm(uimm, sf, &enc)) {
                uint32_t opc = alu == ALU_OR ? 1 : alu == ALU_XOR ? 2 : 0;
                logic_imm(sf, opc, S2, dst, enc);
                if (!dst_is_reg) {
                    ldst(0, sz, S2, a);
                } else {
                    gpr_write(dst_gpr, sz, dst_high, S2);
                }
                return;
            }
        }
    }

    /* General path: value, then store or register write, then flags. */
    if (use_imm) {
        src = imm_to(in, S1);
    }
    bool need_r = wb || (live & F_P) || alu == ALU_OR || alu == ALU_XOR;
    if (need_r) {
        alu_value(alu, sz, S2, dst, src);
    }
    if (wb && !dst_is_reg) {
        ldst(0, sz, S2, a);
    }
    if (live) {
        /*
         * A register destination must keep its old value until flags are
         * done: dst may be a pinned register.
         */
        alu_flags(alu, sz, live, dst, src, S2);
    }
    if (wb && dst_is_reg) {
        gpr_write(dst_gpr, sz, dst_high, S2);
    }
}

static void emit_incdec(const Insn *in, int live)
{
    int sz = in->sz, sf = sz == 8;
    bool dec = in->sub, mem = !in->rm_reg;
    if (in->lock && mem) {
        movimm(S1, dec ? ~0ULL : 1);
        int addr = addr_reg(in);
        lse(0, sz, S1, S0, addr);
        if (live & F_C) {
            cset(S2, 2);
        }
        if (live) {
            if (sz >= 4) {
                if (live & F_A) {
                    mov_reg(1, R_AF, S0);
                }
                add_imm(sf, dec, 1, (live & (F_P | F_A)) ? S3 : XZR, S0, 1);
                if (live & (F_P | F_A)) {
                    mov_reg(0, R_PF, S3);
                }
                if (live & F_C) {
                    rmif(S2, 63, 2);
                }
            } else {
                movimm(S1, 1);
                alu_value(dec ? ALU_SUB : ALU_ADD, sz, S3, S0, S1);
                mov_reg(1, AD, S2);
                alu_flags(dec ? ALU_SUB : ALU_ADD, sz, live & ~F_C, S0, S1, S3);
                if (live & F_C) {
                    rmif(AD, 63, 2);
                }
            }
        }
        return;
    }
    Addr a = { 0 };
    if (mem) {
        a = addr_prepare(in, sz);
        ldst(1, sz, S0, a);
    }
    int d = mem ? S0 : gpr_read(in->rm, sz, in->high_rm, S3);
    if (sz >= 4 && !mem) {
        if (live & F_C) {
            cset(S2, 2);
        }
        if (live & F_A) {
            mov_reg(1, R_AF, d);
        }
        add_imm(sf, dec, live != 0, in->rm, d, 1);
        if (live & (F_P | F_A)) {
            mov_reg(0, R_PF, in->rm);
        }
        if (live & F_C) {
            rmif(S2, 63, 2);
        }
        return;
    }
    if (sz >= 4 && mem) {
        add_imm(sf, dec, 0, S2, d, 1);
        /*
         * Store before updating flags so a write #PF leaves NZCV/AF/PF
         * intact.
         */
        ldst(0, sz, S2, a);
        if (live) {
            if (live & F_C) {
                cset(S4, 2);
            }
            if (live & F_A) {
                mov_reg(1, R_AF, d);
            }
            add_imm(sf, dec, 1, XZR, d, 1);
            if (live & (F_P | F_A)) {
                mov_reg(0, R_PF, S2);
            }
            if (live & F_C) {
                rmif(S4, 63, 2);
            }
        }
        return;
    }
    if (!live) {
        add_imm(0, dec, 0, S2, d, 1);
        if (mem) {
            ldst(0, sz, S2, a);
        } else {
            gpr_write(in->rm, sz, in->high_rm, S2);
        }
        return;
    }
    movimm(S1, 1);
    alu_value(dec ? ALU_SUB : ALU_ADD, sz, S2, d, S1);
    if (mem) {
        ldst(0, sz, S2, a);
    }
    if (live) {
        int saved = S0 == d ? S4 : S0;
        if (live & F_C) {
            cset(saved, 2);
        }
        alu_flags(dec ? ALU_SUB : ALU_ADD, sz, live & ~F_C, d, S1, S2);
        if (live & F_C) {
            rmif(saved, 63, 2);
        }
    }
    if (!mem) {
        gpr_write(in->rm, sz, in->high_rm, S2);
    }
}

static void emit_neg_not(const Insn *in, int live)
{
    int sz = in->sz, sf = sz == 8;
    bool mem = !in->rm_reg, neg = in->op == OP_NEG;
    if (in->lock) {
        int addr = addr_reg(in);
        uint32_t *head = tr_cc;
        load_for_cas(sz, S0, addr);
        if (neg) {
            add_reg(1, 1, 0, S2, XZR, S0, 0);
        } else {
            logic_reg(1, 1, 1, S2, XZR, S0);
        }
        mov_reg(1, S3, S0);
        casal(sz, S3, S2, addr);
        logic_reg(1, 2, 0, S3, S3, S0);
        cbz(1, 1, S3, (int)(head - tr_cc));
        if (neg) {
            alu_flags(ALU_SUB, sz, live, XZR, S0, S2);
        }
        return;
    }
    Addr a = { 0 };
    if (mem) {
        a = addr_prepare(in, sz);
        ldst(1, sz, S0, a);
    }
    int d = mem ? S0 : gpr_read(in->rm, sz, in->high_rm, S3);
    if (!mem && sz >= 4) {
        if (!neg) {
            logic_reg(sf, 1, 1, in->rm, XZR, d);
            return;
        }
        if (live & F_A) {
            mov_reg(1, R_AF, d);
        }
        add_reg(sf, 1, live != 0, in->rm, XZR, d, 0);
        if (live & F_P) {
            mov_reg(0, R_PF, in->rm);
        }
        return;
    }
    if (neg) {
        add_reg(1, 1, 0, S2, XZR, d, 0);
    } else {
        logic_reg(1, 1, 1, S2, XZR, d);
    }
    if (mem) {
        ldst(0, sz, S2, a);
    }
    if (neg) {
        alu_flags(ALU_SUB, sz, live, XZR, d, S2);
    }
    if (!mem) {
        gpr_write(in->rm, sz, in->high_rm, S2);
    }
}

/* ---- shifts ---- */
static void apply_helper_flags(void)
{
    msr_nzcv(S2);
    mov_reg(1, R_PF, S3);
    mov_reg(1, R_AF, S4);
}

static void emit_shift(const Insn *in, int live)
{
    int sz = in->sz, sf = sz == 8, bits = sz * 8,
        kind = in->sub == SH_SAL ? SH_SHL : in->sub;
    bool mem = !in->rm_reg, rot = kind < SH_SHL,
         thru = kind == SH_RCL || kind == SH_RCR;
    Addr a = { 0 };
    if (in->has_imm && !in->imm) {
        /*
         * Masked count of zero: nothing happens except the accesses to
         * memory, and the zero-extension of a 32-bit register.
         */
        if (mem) {
            a = addr_prepare(in, sz);
            ldst(1, sz, S0, a);
            ldst(0, sz, S0, a);
        } else if (sz == 4) {
            mov_reg(0, in->rm, in->rm);
        }
        return;
    }
    if (mem) {
        a = addr_prepare(in, sz);
        ldst(1, sz, S0, a);
    }
    int d = mem ? S0 : gpr_read(in->rm, sz, in->high_rm, S3);
    if (sz < 4 && !thru && !live && !(in->by_cl && rot)) {
        /*
         * Narrow with no flags wanted: the value extended to 32 bits, a
         * 32-bit shift, whose count is masked to 5 bits as x86's is, then
         * the low part.
         */
        if (kind == SH_SAR) {
            sbfx(0, S0, d, 0, bits);
        } else {
            ubfx(0, S0, d, 0, bits);
        }
        if (in->by_cl) {
            var_shift(0,
                      kind == SH_SHL   ? 0
                      : kind == SH_SHR ? 1
                                       : 2,
                      S0, S0, 1);
        } else {
            int count = (int)in->imm & 31;
            if (rot) {
                int k = count % bits;
                k = kind == SH_ROL ? k : (bits - k) % bits;
                if (k) { /* as a left rotate */
                    lsl_imm(0, S1, S0, k);
                    logic_sh(0, 1, 0, S0, S1, S0, 1, bits - k);
                }
            } else if (count) {
                if (kind == SH_SHL) {
                    lsl_imm(0, S0, S0, count);
                } else if (kind == SH_SHR) {
                    lsr_imm(0, S0, S0, count);
                } else {
                    asr_imm(0, S0, S0, count);
                }
            }
        }
        if (mem) {
            ldst(0, sz, S0, a);
        } else {
            gpr_write(in->rm, sz, in->high_rm, S0);
        }
        return;
    }
    if (sz < 4 && !thru) {
        if (in->has_imm) {
            int n = (int)in->imm & 31; /* masked-zero returned above */
            if (kind == SH_SAR) {
                sbfx(0, S1, d, 0, bits);
            } else {
                ubfx(0, S1, d, 0, bits);
            }
            if (rot) {
                int k = n % bits;
                int lk = kind == SH_ROL ? k : (bits - k) % bits;
                if (lk) {
                    lsl_imm(0, S2, S1, lk);
                    logic_sh(0, 1, 0, S2, S2, S1, 1, bits - lk);
                    ubfx(0, S2, S2, 0, bits);
                } else {
                    mov_reg(0, S2, S1);
                }
                if (mem) {
                    ldst(0, sz, S2, a);
                } else {
                    gpr_write(in->rm, sz, in->high_rm, S2);
                }
                if (live & F_C) {
                    rmif(S2, kind == SH_ROL ? 63 : (bits - 2) & 63, 2);
                    cfinv();
                }
                if (live & F_V) {
                    if (kind == SH_ROL) {
                        logic_sh(0, 2, 0, S3, S2, S2, 1, bits - 1);
                        rmif(S3, 0, 1);
                    } else {
                        logic_sh(0, 2, 0, S3, S2, S2, 1, 1);
                        rmif(S3, bits - 2, 1);
                    }
                }
                return;
            }
            if (kind == SH_SHL) {
                if (n < bits) {
                    lsl_imm(0, S2, S1, n);
                    ubfx(0, S2, S2, 0, bits);
                } else {
                    movimm(S2, 0);
                }
            } else if (kind == SH_SHR) {
                if (n < bits) {
                    lsr_imm(0, S2, S1, n);
                } else {
                    movimm(S2, 0);
                }
            } else {
                asr_imm(0, S2, S1, n);
            }
            if (mem) {
                ldst(0, sz, S2, a);
            } else {
                gpr_write(in->rm, sz, in->high_rm, S2);
            }
            if (kind == SH_SAR) {
                /* S2 is already sign-extended to 32 bits */
                logic_reg(0, 3, 0, XZR, S2, S2);
            } else {
                lsl_imm(0, S3, S2, 32 - bits);
                logic_reg(0, 3, 0, XZR, S3, S3);
            }
            if (live & F_C) {
                if (kind == SH_SHL) {
                    if (n <= bits) {
                        rmif(S1, (bits - n - 1) & 63, 2);
                    }
                } else if (kind == SH_SHR) {
                    if (n <= bits) {
                        rmif(S1, (n - 2) & 63, 2);
                    }
                } else {
                    int bit = n < bits ? n - 1 : bits - 1;
                    rmif(S1, (bit - 1) & 63, 2);
                }
            }
            cfinv();
            if (live & F_V) {
                if (kind == SH_SHL && n <= bits) {
                    lsr_imm(0, S3, S1, bits - n);
                    logic_sh(0, 2, 0, S3, S3, S2, 1, bits - 1);
                    rmif(S3, 0, 1);
                } else if (kind == SH_SHR) {
                    rmif(S1, bits - 1, 1);
                }
            }
            if (live & (F_P | F_A)) {
                mov_reg(0, R_PF, S2);
            }
            if (live & F_A) {
                mov_reg(1, R_AF, R_PF);
            }
            return;
        }
        if (in->by_cl && !rot) {
            and_imm_w(S5, 1, 31);
            if (kind == SH_SAR) {
                sbfx(1, S1, d, 0, bits);
            } else {
                ubfx(1, S1, d, 0, bits);
            }
            if (kind == SH_SHL) {
                var_shift(1, 0, S2, S1, S5);
                ubfx(0, S2, S2, 0, bits);
            } else if (kind == SH_SHR) {
                var_shift(1, 1, S2, S1, S5);
            } else {
                var_shift(1, 2, S2, S1, S5);
            }
            if (mem) {
                ldst(0, sz, S2, a);
            } else {
                gpr_write(in->rm, sz, in->high_rm, S2);
            }
            if (live) {
                uint32_t *skip = tr_cc;
                cbz(0, 0, S5, 0);
                lsl_imm(0, S3, S2, 32 - bits);
                logic_reg(0, 3, 0, XZR, S3, S3);
                if (kind == SH_SHL) {
                    var_shift(1, 0, S3, S1, S5);
                    if (live & F_C) {
                        rmif(S3, bits - 1, 2);
                    }
                    cfinv();
                    if (live & F_V) {
                        logic_sh(1, 2, 0, S3, S3, S3, 1, 1);
                        rmif(S3, bits - 1, 1);
                    }
                } else {
                    if (live & F_C) {
                        add_imm(0, 1, 0, S3, S5, 1);
                        var_shift(1, 1, S3, S1, S3);
                        rmif(S3, 63, 2);
                    }
                    cfinv();
                    if ((live & F_V) && kind == SH_SHR) {
                        rmif(S1, bits - 1, 1);
                    }
                }
                if (live & (F_P | F_A)) {
                    mov_reg(0, R_PF, S2);
                }
                if (live & F_A) {
                    mov_reg(1, R_AF, R_PF);
                }
                patch(skip);
            }
            return;
        }
        if (in->by_cl && rot) {
            and_imm_w(S5, 1, 31);
            ubfx(0, S1, d, 0, bits);
            if (bits == 8) {
                logic_sh(0, 1, 0, S1, S1, S1, 0, 8);
            }
            logic_sh(0, 1, 0, S1, S1, S1, 0, 16);
            if (kind == SH_ROL) {
                add_reg(0, 1, 0, S3, XZR, S5, 0);
                var_shift(0, 3, S2, S1, S3);
            } else {
                var_shift(0, 3, S2, S1, S5);
            }
            ubfx(0, S2, S2, 0, bits);
            if (mem) {
                ldst(0, sz, S2, a);
            } else {
                gpr_write(in->rm, sz, in->high_rm, S2);
            }
            if (live & (F_C | F_V)) {
                uint32_t *skip = tr_cc;
                cbz(0, 0, S5, 0);
                if (live & F_C) {
                    rmif(S2, kind == SH_ROL ? 63 : (bits - 2) & 63, 2);
                    cfinv();
                }
                if (live & F_V) {
                    if (kind == SH_ROL) {
                        logic_sh(0, 2, 0, S3, S2, S2, 1, bits - 1);
                        rmif(S3, 0, 1);
                    } else {
                        logic_sh(0, 2, 0, S3, S2, S2, 1, 1);
                        rmif(S3, bits - 2, 1);
                    }
                }
                patch(skip);
            }
            return;
        }
    }
    if (thru && sz >= 4) {
        /*
         * rcl and rcr rotate the operand and CF as one value of bits + 1.
         * Only CF and OF change, as in helper_shift(): CF is the last bit out,
         * OF from the result at every count. A count below the width is
         * never 0 modulo bits + 1, so no round trips. S4 is free only until
         * the store.
         */
        bool left = kind == SH_RCL;
        int r = S2;
        if (in->by_cl) {
            and_imm_w(S5, 1, bits - 1);
            /*
             * a count of zero still writes: the operand as it was, and a
             * 32-bit register's upper half cleared
             */
            mov_reg(sf, r, d);
            uint32_t *zero = tr_cc;
            cbz(0, 0, S5, 0);
            cset(S1, 3); /* CF: canonical C is its inverse */
            /* -count: bits - count to a variable shift */
            add_reg(0, 1, 0, S3, XZR, S5, 0);
            var_shift(sf, left ? 0 : 1, r, d, S5);
            if (left) {
                /*
                 * the bits wrapping round skip CF's place: one position,
                 * then bits - count more
                 */
                lsr_imm(sf, S4, d, 1);
                var_shift(sf, 1, S4, S4, S3);
                logic_reg(sf, 1, 0, r, r, S4);
                add_imm(0, 1, 0, S4, S5, 1);
                var_shift(sf, 0, S4, S1, S4); /* CF lands at count - 1 */
            } else {
                /* CF below the operand, then both up by bits - count */
                logic_sh(sf, 1, 0, S4, S1, d, 0, 1);
                var_shift(sf, 0, S4, S4, S3);
            }
            logic_reg(sf, 1, 0, r, r, S4);
            patch(zero);
            if (mem) {
                ldst(0, sz, r, a);
            }
            if (live & (F_C | F_V)) {
                uint32_t *skip = tr_cc;
                cbz(0, 0, S5, 0);
                if (!left) {
                    add_imm(0, 1, 0, S3, S5, 1);
                }
                /*
                 * bit 0: the last bit out, at bits - count going left and
                 * count - 1 going right
                 */
                var_shift(sf, 1, S3, d, S3);
                if (live & F_C) {
                    rmif(S3, 63, 2);
                    cfinv();
                }
                if (live & F_V) {
                    if (left) {
                        logic_sh(1, 2, 0, S3, S3, r, 1, bits - 1);
                        rmif(S3, 0, 1);
                    } else {
                        logic_sh(1, 2, 0, S3, r, r, 1, 1);
                        rmif(S3, bits - 2, 1);
                    }
                }
                patch(skip);
            }
        } else {
            /* 1 to bits - 1: the decoder masked it and zero returned above */
            int n = (int)in->imm;
            cset(S1, 3);
            if (left) {
                lsl_imm(sf, r, d, n);
                if (n > 1) {
                    logic_sh(sf, 1, 0, r, r, d, 1, bits + 1 - n);
                }
                logic_sh(sf, 1, 0, r, r, S1, 0, n - 1);
            } else {
                lsr_imm(sf, r, d, n);
                if (n > 1) {
                    logic_sh(sf, 1, 0, r, r, d, 0, bits + 1 - n);
                }
                logic_sh(sf, 1, 0, r, r, S1, 0, bits - n);
            }
            if (mem) {
                ldst(0, sz, r, a);
            }
            if (live & F_C) {
                rmif(d, ((left ? bits - n : n - 1) - 1) & 63, 2);
                cfinv();
            }
            if (live & F_V) {
                if (left) {
                    /* the result's top bit against the bit that went out */
                    logic_sh(1, 2, 0, S3, r, d, 0, n - 1);
                    rmif(S3, bits - 1, 1);
                } else {
                    logic_sh(1, 2, 0, S3, r, r, 1, 1);
                    rmif(S3, bits - 2, 1);
                }
            }
        }
        if (!mem) {
            gpr_write(in->rm, sz, in->high_rm, r);
        }
        return;
    }
    if (sz < 4) {
        /*
         * RCL and RCR with 8 and 16 bits. Flags come back as data so a store
         * can still fault first.
         */
        if (d != S0) {
            mov_reg(1, S0, d);
        }
        if (in->by_cl) {
            mov_reg(1, S1, 1);
        } else {
            movimm(S1, (uint64_t)in->imm);
        }
        movimm(S2, (uint64_t)kind | (uint64_t)sz << 8);
        call_stub(HELPER_SHIFT);
        if (mem) {
            ldst(0, sz, S0, a);
        }
        apply_helper_flags();
        if (!mem) {
            gpr_write(in->rm, sz, in->high_rm, S0);
        }
        return;
    }
    if (mem || live) {
        if (d != S0) {
            mov_reg(1, S0, d);
        }
        d = S0;
    }
    int rd = mem ? S2 : in->rm;
    if (in->by_cl) {
        if (rot) {
            and_imm_w(S5, 1, bits - 1);
            if (kind == SH_ROL) {
                add_reg(0, 1, 0, S3, XZR, S5, 0);
                var_shift(sf, 3, rd, d, S3);
            } else {
                var_shift(sf, 3, rd, d, S5);
            }
            if (mem) {
                ldst(0, sz, rd, a);
            }
            if (live) {
                uint32_t *skip = tr_cc;
                cbz(0, 0, S5, 0);
                if (live & F_C) {
                    rmif(rd, kind == SH_ROL ? 63 : (bits - 2) & 63, 2);
                    cfinv();
                }
                if (live & F_V) {
                    if (kind == SH_ROL) {
                        logic_sh(1, 2, 0, S3, rd, rd, 1, bits - 1);
                        rmif(S3, 0, 1);
                    } else {
                        logic_sh(1, 2, 0, S3, rd, rd, 1, 1);
                        rmif(S3, bits - 2, 1);
                    }
                }
                patch(skip);
            }
            return;
        }
        int op2 = kind == SH_SHL ? 0 : kind == SH_SHR ? 1 : 2;
        /*
         * RCX/ECX can be both the value and CL. Save the effective flag
         * count before writing it.
         */
        bool count_in_destination = !mem && in->rm == 1 && live;
        if (count_in_destination) {
            and_imm_w(S1, 1, bits - 1);
        }
        var_shift(sf, op2, rd, d, 1);
        if (mem) {
            ldst(0, sz, rd, a);
        }
        if (live) {
            if (!count_in_destination) {
                and_imm_w(S1, 1, bits - 1);
            }
            uint32_t *skip = tr_cc;
            cbz(0, 0, S1, 0);
            if (kind == SH_SHL) {
                /* -count, mod width: bits - count */
                add_reg(0, 1, 0, S3, XZR, S1, 0);
                var_shift(sf, 1, S3, d, S3);
            } else {
                add_imm(0, 1, 0, S3, S1, 1);
                var_shift(sf, 1, S3, d, S3);
            }
            logic_reg(sf, 3, 0, XZR, rd, rd);
            rmif(S3, 63, 2);
            cfinv();
            /*
             * only count 1 defines OF; the other counts may take the same
             * value
             */
            if (live & F_V) {
                if (kind == SH_SHL) {
                    logic_sh(1, 2, 0, S3, S3, rd, 1, bits - 1);
                    rmif(S3, 0, 1);
                } else if (kind == SH_SHR) {
                    rmif(d, bits - 1, 1);
                }
            }
            if (live & F_P) {
                mov_reg(0, R_PF, rd);
            }
            patch(skip);
        }
        return;
    }
    int n = (int)in->imm;
    if (rot) {
        int amount = kind == SH_ROL ? bits - n : n;
        extr(sf, rd, d, d, amount);
        if (mem) {
            ldst(0, sz, rd, a);
        }
        if (live & F_C) {
            rmif(rd, kind == SH_ROL ? 63 : (bits - 2) & 63, 2);
            cfinv();
        }
        if ((live & F_V) && n == 1) {
            if (kind == SH_ROL) {
                /* r ^ (r >> msb): bit 0 is msb ^ bit 0 */
                logic_sh(1, 2, 0, S3, rd, rd, 1, bits - 1);
                rmif(S3, 0, 1);
            } else {
                logic_sh(1, 2, 0, S3, rd, rd, 1, 1);
                rmif(S3, bits - 2, 1);
            }
        }
        return;
    }
    if (kind == SH_SHL) {
        lsl_imm(sf, rd, d, n);
    } else {
        bitfield(sf, kind == SH_SHR ? 2 : 0, rd, d, n, bits - 1);
    }
    if (mem) {
        ldst(0, sz, rd, a);
    }
    if (live) {
        logic_reg(sf, 3, 0, XZR, rd, rd);
        if (live & F_C) {
            int bit = kind == SH_SHL ? bits - n : n - 1;
            rmif(d, (bit - 1) & 63, 2);
        }
        cfinv();
        if ((live & F_V) && n == 1) {
            if (kind == SH_SHL) {
                logic_sh(1, 2, 0, S3, d, d, 0, 1);
                rmif(S3, bits - 1, 1);
            } else if (kind == SH_SHR) {
                rmif(d, bits - 1, 1);
            }
        }
        if (live & F_P) {
            mov_reg(0, R_PF, rd);
        }
    }
}

static void emit_shd(const Insn *in, int live)
{
    int sz = in->sz, sf = sz == 8, bits = sz * 8;
    bool mem = !in->rm_reg, right = in->sub;
    Addr a = { 0 };
    if (in->has_imm && !in->imm) {
        if (mem) {
            a = addr_prepare(in, sz);
            ldst(1, sz, S0, a);
            ldst(0, sz, S0, a);
        } else if (sz == 4) {
            mov_reg(0, in->rm, in->rm);
        }
        return;
    }
    if (mem) {
        a = addr_prepare(in, sz);
        ldst(1, sz, S0, a);
    }
    int d = mem ? S0 : in->rm;
    if (sz >= 4 && in->has_imm) {
        int n = (int)in->imm;
        if (d != S0) {
            mov_reg(1, S0, d);
            d = S0;
        }
        int rd = mem ? S2 : in->rm;
        if (right) {
            extr(sf, rd, in->reg, d, n);
        } else {
            extr(sf, rd, d, in->reg, bits - n);
        }
        if (mem) {
            ldst(0, sz, rd, a);
        }
        if (live) {
            logic_reg(sf, 3, 0, XZR, rd, rd);
            if (live & F_C) {
                int bit = right ? n - 1 : bits - n;
                rmif(d, (bit - 1) & 63, 2);
            }
            cfinv();
            if ((live & F_V) && n == 1) {
                logic_reg(1, 2, 0, S3, d, rd);
                rmif(S3, bits - 1, 1);
            }
            if (live & F_P) {
                mov_reg(0, R_PF, rd);
            }
        }
        return;
    }
    if (sz >= 4 && in->by_cl) {
        and_imm_w(S5, 1, bits - 1);
        if (d != S0) {
            mov_reg(1, S0, d);
            d = S0;
        }
        mov_reg(sf, S2, S0);
        uint32_t *zero = tr_cc;
        cbz(0, 0, S5, 0);
        if (right) {
            var_shift(sf, 1, S2, S0, S5);
            add_reg(0, 1, 0, S3, XZR, S5, 0);
            var_shift(sf, 0, S3, in->reg, S3);
        } else {
            var_shift(sf, 0, S2, S0, S5);
            add_reg(0, 1, 0, S3, XZR, S5, 0);
            var_shift(sf, 1, S3, in->reg, S3);
        }
        logic_reg(sf, 1, 0, S2, S2, S3);
        patch(zero);
        if (mem) {
            ldst(0, sz, S2, a);
        } else {
            mov_reg(sf, in->rm, S2);
        }
        if (live) {
            uint32_t *skip_f = tr_cc;
            cbz(0, 0, S5, 0);
            logic_reg(sf, 3, 0, XZR, S2, S2);
            if (live & F_C) {
                if (right) {
                    add_imm(0, 1, 0, S3, S5, 1);
                    var_shift(sf, 1, S3, S0, S3);
                } else {
                    add_reg(0, 1, 0, S3, XZR, S5, 0);
                    var_shift(sf, 1, S3, S0, S3);
                }
                rmif(S3, 63, 2);
            }
            cfinv();
            if (live & F_V) {
                logic_reg(1, 2, 0, S3, S0, S2);
                rmif(S3, bits - 1, 1);
            }
            if (live & (F_P | F_A)) {
                mov_reg(0, R_PF, S2);
            }
            if (live & F_A) {
                mov_reg(1, R_AF, R_PF);
            }
            patch(skip_f);
        }
        return;
    }
    if (d != S0) {
        mov_reg(1, S0, d);
    }
    mov_reg(1, S1, in->reg);
    if (in->by_cl) {
        mov_reg(1, S2, 1);
    } else {
        movimm(S2, (uint64_t)in->imm);
    }
    movimm(S3, right);
    call_stub(HELPER_DOUBLE_SHIFT);
    if (mem) {
        ldst(0, sz, S0, a);
    }
    apply_helper_flags();
    if (!mem) {
        gpr_write(in->rm, sz, false, S0);
    }
}

/*
 * ---- multiply and divide ---- Flags after multiply: CF=OF=(hi != cmp). The
 * other arithmetic flags are undefined and left.
 */
static void mul_flags(int hi, int cmp_val, int live)
{
    if (!(live & (F_C | F_V))) {
        return;
    }
    add_reg(1, 1, 1, XZR, hi, cmp_val, 0);
    cset(S4, 0);
    add_imm(1, 0, 0, S4, S4, 1);
    rmif(S4, 0, 3);
}

static void emit_mul1(const Insn *in, int live)
{
    int sz = in->sz;
    bool sign = in->sub;
    if (!in->rm_reg) {
        ldst(1, sz, S0, addr_prepare(in, sz));
    }
    int s = in->rm_reg ? gpr_read(in->rm, sz, in->high_rm, S0) : S0;
    if (sz == 8) {
        if (sign) {
            smulh(S2, 0, s);
        } else {
            umulh(S2, 0, s);
        }
        mul(1, S3, 0, s);
        if (sign) {
            asr_imm(1, S1, S3, 63);
            mul_flags(S2, S1, live);
        } else {
            mul_flags(S2, XZR, live);
        }
        mov_reg(1, 0, S3);
        mov_reg(1, 2, S2);
        return;
    }
    if (sign) {
        sext64(S1, 0, sz);
        sext64(S3, s, sz);
    } else {
        uext(S1, 0, sz);
        uext(S3, s, sz);
    }
    mul(1, S2, S1, S3);
    if (sign) {
        sext64(S1, S2, sz);
    } else {
        uext(S1, S2, sz);
    }
    mul_flags(S2, S1, live);
    if (sz == 4) {
        mov_reg(0, 0, S2);
        lsr_imm(1, S2, S2, 32);
        mov_reg(0, 2, S2);
    } else if (sz == 2) {
        bfi(1, 0, S2, 0, 16);
        lsr_imm(0, S2, S2, 16);
        bfi(1, 2, S2, 0, 16);
    } else {
        bfi(1, 0, S2, 0, 16);
    }
}

static void emit_imul(const Insn *in, int live)
{
    int sz = in->sz;
    if (!in->rm_reg) {
        ldst(1, sz, S0, addr_prepare(in, sz));
    }
    int s = in->rm_reg ? in->rm : S0;
    int a = in->has_imm ? S1 : in->reg;
    if (in->has_imm) {
        movimm(S1, (uint64_t)in->imm);
    }
    if (sz == 8) {
        if (live & (F_C | F_V)) {
            smulh(S3, a, s);
            mul(1, S2, a, s);
            asr_imm(1, S4, S2, 63);
            mul_flags(S3, S4, live);
            mov_reg(1, in->reg, S2);
        } else {
            mul(1, in->reg, a, s);
        }
        return;
    }
    if (sz == 4 && !(live & (F_C | F_V))) {
        mul(0, in->reg, a, s);
        return;
    }
    sext64(S3, a, sz);
    sext64(S2, s, sz);
    mul(1, S2, S3, S2);
    sext64(S3, S2, sz);
    mul_flags(S2, S3, live);
    gpr_write(in->reg, sz, false, S2);
}

/* 128 by 64 bits */
static void emit_long_div(bool sign)
{
    movimm(S3, sign);
    call_stub(HELPER_DIV);
    cbz(0, 0, S2, 2);
    svc(SVC_DE);
}

static void emit_div(const Insn *in)
{
    int sz = in->sz;
    bool sign = in->sub;
    if (!in->rm_reg) {
        ldst(1, sz, S0, addr_prepare(in, sz));
    }
    int s = in->rm_reg ? gpr_read(in->rm, sz, in->high_rm, S0) : S0;
    if (sz == 4) {
        /*
         * edx:eax in 64 bits fits the hardware divider; a quotient that does
         * not fit is #DE.
         */
        if (sign) {
            sext64(S1, s, 4);
        } else {
            uext(S1, s, 4);
        }
        cbz(1, 1, S1, 2);
        svc(SVC_DE);
        mov_reg(0, S3, 0);
        logic_sh(1, 1, 0, S3, S3, 2, 0, 32);
        if (sign) {
            sdiv(1, S2, S3, S1);
        } else {
            udiv(1, S2, S3, S1);
        }
        if (sign) {
            sext64(S4, S2, 4);
        } else {
            uext(S4, S2, 4);
        }
        logic_reg(1, 2, 0, S4, S4, S2);
        cbz(0, 1, S4, 2);
        svc(SVC_DE);
        msub(1, S3, S2, S1, S3);
        mov_reg(0, 0, S2);
        mov_reg(0, 2, S3);
        return;
    }
    if (sz == 8) {
        cbz(1, 1, s, 2);
        svc(SVC_DE);
        uint32_t *to_slow;
        if (sign) {
            /* rdx ^ (rax >> 63), arithmetic */
            logic_sh(1, 2, 0, S1, 2, 0, 2, 63);
            to_slow = tr_cc;
            cbz(1, 1, S1, 0);
            add_imm(1, 0, 0, S1, s, 1);
            uint32_t *to_slow2 = tr_cc;
            cbz(0, 1, S1, 0);
            sdiv(1, S2, 0, s);
            msub(1, S3, S2, s, 0);
            mov_reg(1, 0, S2);
            mov_reg(1, 2, S3);
            uint32_t *done = tr_cc;
            b_rel(0);
            patch(to_slow);
            patch(to_slow2);
            mov_reg(1, S2, s);
            mov_reg(1, S0, 0);
            mov_reg(1, S1, 2);
            emit_long_div(true);
            mov_reg(1, 0, S0);
            mov_reg(1, 2, S1);
            patch(done);
        } else {
            to_slow = tr_cc;
            cbz(1, 1, 2, 0);
            udiv(1, S2, 0, s);
            msub(1, S3, S2, s, 0);
            mov_reg(1, 0, S2);
            mov_reg(1, 2, S3);
            uint32_t *done = tr_cc;
            b_rel(0);
            patch(to_slow);
            mov_reg(1, S2, s);
            mov_reg(1, S0, 0);
            mov_reg(1, S1, 2);
            emit_long_div(false);
            mov_reg(1, 0, S0);
            mov_reg(1, 2, S1);
            patch(done);
        }
        return;
    }
    /*
     * 8-bit (AX / r/m8 -> AL quo, AH rem) and 16-bit (DX:AX / r/m16 -> AX
     * quo, DX rem) inline.
     */
    if (sz == 1) {
        if (sign) {
            sbfx(0, S1, s, 0, 8);
        } else {
            ubfx(0, S1, s, 0, 8);
        }
        cbz(1, 0, S1, 2);
        svc(SVC_DE);
        if (sign) {
            sbfx(0, S3, 0, 0, 16);
        } else {
            ubfx(0, S3, 0, 0, 16);
        }
        if (sign) {
            sdiv(0, S2, S3, S1);
        } else {
            udiv(0, S2, S3, S1);
        }
        if (sign) {
            sbfx(0, S4, S2, 0, 8);
        } else {
            ubfx(0, S4, S2, 0, 8);
        }
        logic_reg(0, 2, 0, S4, S4, S2);
        cbz(0, 0, S4, 2);
        svc(SVC_DE);
        msub(0, S3, S2, S1, S3);
        bfi(1, 0, S2, 0, 8);
        bfi(1, 0, S3, 8, 8);
        return;
    }
    if (sign) {
        sbfx(1, S1, s, 0, 16);
    } else {
        ubfx(1, S1, s, 0, 16);
    }
    cbz(1, 1, S1, 2);
    svc(SVC_DE);
    ubfx(1, S3, 0, 0, 16);
    bfi(1, S3, 2, 16, 16);
    if (sign) {
        sbfx(1, S3, S3, 0, 32);
    }
    if (sign) {
        sdiv(1, S2, S3, S1);
    } else {
        udiv(1, S2, S3, S1);
    }
    if (sign) {
        sbfx(1, S4, S2, 0, 16);
    } else {
        ubfx(1, S4, S2, 0, 16);
    }
    logic_reg(1, 2, 0, S4, S4, S2);
    cbz(0, 1, S4, 2);
    svc(SVC_DE);
    msub(1, S3, S2, S1, S3);
    bfi(1, 0, S2, 0, 16);
    bfi(1, 2, S3, 0, 16);
}

/* ---- bit operations ---- */
static void emit_bt(const Insn *in, int live)
{
    int sz = in->sz, bits = sz * 8, sub = in->sub;
    bool mem = !in->rm_reg;
    int cnt = S1;
    Addr a = { 0 };
    int addr = -1;
    if (in->has_imm) {
        movimm(S1, (uint64_t)in->imm & (bits - 1));
    } else if (!mem) {
        and_imm_w(S1, in->reg, bits - 1);
    } else {
        /*
         * The bit offset is signed and can reach outside the addressed
         * operand. It is a part of the address before that wraps.
         */
        Insn t = *in;
        t.seg = 0;
        addr = addr_reg(&t);
        sext64(S3, in->reg, sz);
        asr_imm(1, S3, S3, bits == 64 ? 6 : bits == 32 ? 5 : 4);
        add_reg(!in->addr32, 0, 0, AD, addr, S3, log2sz(sz));
        if (in->addr16) {
            ubfx(0, AD, AD, 0, 16);
        }
        if (in->seg) {
            add_reg(!tr_compat, 0, 0, AD, AD,
                    in->seg == 1 ? R_FSBASE : R_GSBASE, 0);
        }
        addr = AD;
        and_imm_w(S1, in->reg, bits - 1);
    }
    if (mem && addr < 0) {
        if (in->lock || sub) {
            addr = addr_reg(in);
        }
    }
    if (in->lock) {
        movimm(S4, 1);
        var_shift(1, 0, S4, S4, cnt);
        lse(sub == 1 ? 3 : sub == 2 ? 1 : 2, sz, S4, S0, addr);
        var_shift(1, 1, S3, S0, cnt);
        if (live & F_C) {
            rmif(S3, 63, 2);
            cfinv();
        }
        return;
    }
    if (mem) {
        if (addr >= 0) {
            a.base = addr;
            a.imm = 0;
            a.reg_form = false;
        } else {
            a = addr_prepare(in, sz);
        }
        ldst(1, sz, S0, a);
    }
    int v = mem ? S0 : in->rm;
    var_shift(1, 1, S3, v, cnt);
    if (sub) {
        movimm(S4, 1);
        var_shift(1, 0, S4, S4, cnt);
        logic_reg(1, sub == 1 ? 1 : sub == 2 ? 0 : 2, sub == 2, S2, v, S4);
        if (mem) {
            ldst(0, sz, S2, a);
        } else {
            gpr_write(in->rm, sz, false, S2);
        }
    }
    if (live & F_C) {
        rmif(S3, 63, 2);
        cfinv();
    }
}

static void emit_bitscan(const Insn *in, int live)
{
    int sz = in->sz;
    if (!in->rm_reg) {
        ldst(1, sz, S0, addr_prepare(in, sz));
    }
    int s0 = in->rm_reg ? in->rm : S0;
    uext(S1, s0, sz);
    if (in->op == OP_BSF || in->op == OP_BSR) {
        /* Z set for a zero source; the other flags are undefined */
        logic_reg(1, 3, 0, XZR, S1, S1);
        if (in->op == OP_BSF) {
            rbit(1, S2, S1);
            clz(1, S2, S2);
        } else {
            clz(1, S2, S1);
            logic_reg(1, 1, 1, S2, XZR, S2); /* ~clz */
            add_imm(1, 0, 0, S2, S2, 64);
        }
        if (sz == 2) {
            mov_reg(0, S3, in->reg);
            csel(0, S3, S3, S2, 0);
            bfi(1, in->reg, S3, 0, 16);
        } else {
            /* A zero source leaves all of the register unchanged. */
            csel(1, in->reg, in->reg, S2, 0);
        }
        if (live & F_P) {
            mov_reg(0, R_PF, S1);
        }
        return;
    }
    /*
     * popcnt: ZF for a zero source, every other arithmetic flag clear.
     * Without a vector register: with CR0.TS that would be a #NM.
     */
    {
        uint32_t m55, m33, m0f;
        logimm(0x5555555555555555ULL, 1, &m55);
        logimm(0x3333333333333333ULL, 1, &m33);
        logimm(0x0F0F0F0F0F0F0F0FULL, 1, &m0f);
        lsr_imm(1, S2, S1, 1);
        logic_imm(1, 0, S2, S2, m55);
        add_reg(1, 1, 0, S2, S1, S2, 0);     /* sub S2, S1, S2 */
        logic_imm(1, 0, S3, S2, m33);
        lsr_imm(1, S4, S2, 2);
        logic_imm(1, 0, S4, S4, m33);
        add_reg(1, 0, 0, S2, S3, S4, 0);       /* add S2, S3, S4 */
        add_reg_sh(1, 0, 0, S2, S2, S2, 1, 4); /* add S2, S2, S2, lsr #4 */
        logic_imm(1, 0, S2, S2, m0f);
        movimm(S3, 0x0101010101010101ULL);
        mul(1, S2, S2, S3);
        lsr_imm(1, S2, S2, 56);
    }
    gpr_write(in->reg, sz, false, S2);
    if (live) {
        /* N from the source's sign bit is wrong for popcnt: clear N below */
        logic_reg(1, 3, 0, XZR, S1, S1);
        rmif(XZR, 0, 8);
        cfinv();
        if (live & F_P) {
            movimm(R_PF, 1);
        }
        if (live & F_A) {
            mov_reg(1, R_AF, R_PF);
        }
    }
}

/*
 * ---- strings ---- REP MOVS and REP STOS, 32 bytes at a time, as long as DF
 * is clear and MOVS can not read what it has written. The registers are
 * exact at the head of the loop. The chunk can be done again after a fault
 * or an interrupt in the middle. General registers only: with CR0.TS a
 * vector register would be a #NM. What remains is for the loop of
 * emit_string().
 */
static void emit_bulk(const Insn *in)
{
    int sz = in->sz, ls = log2sz(sz), n = 32 / sz;
    bool movs = in->sub == 0;
    uint32_t *out[8], *head;
    int outs = 0;
    add_imm(1, 1, 0, S0, 1, n);
    out[outs++] = tr_cc;
    tbz(1, S0, 63, 0);
    if (tr_compat) { /* not across 4 GB */
        for (int reg = movs ? 6 : 7; reg <= 7; reg++) {
            add_reg(1, 0, 0, S0, reg, 1, ls);
            lsr_imm(1, S0, S0, 32);
            out[outs++] = tr_cc;
            cbz(1, 1, S0, 0);
        }
    }
    ldst(1, 8, S0, CPU_FIELD(df));
    out[outs++] = tr_cc;
    tbz(1, S0, 63, 0);
    if (movs) {
        for (int i = 0; i < 2; i++) { /* a chunk apart, whichever is first */
            add_reg(1, 1, 0, S0, i ? 6 : 7, i ? 7 : 6, 0);
            lsr_imm(1, S0, S0, 5);
            out[outs++] = tr_cc;
            cbz(0, 1, S0, 0);
        }
    } else {
        if (sz == 8) {
            mov_reg(1, S2, 0);
        } else {
            ubfx(1, S2, 0, 0, sz * 8);
        }
        for (int width = sz * 8; width < 64; width *= 2) {
            logic_sh(1, 1, 0, S2, S2, S2, 0, width);
        }
    }
    head = tr_cc;
    mark_boundary(INSN_BULK);
    for (int i = 0; i < 2; i++) {
        if (movs) {
            /* ldp S2, S3, [x6, #i * 16] */
            E(0xA9400000u | (uint32_t)i << 16 | S3 << 10 | 6 << 5 | S2);
        }
        /* stp */
        E(0xA9000000u | (uint32_t)i << 16 | (movs ? S3 : S2) << 10 | 7 << 5 |
          S2);
    }
    if (movs) {
        add_imm(1, 0, 0, 6, 6, 32);
    }
    add_imm(1, 0, 0, 7, 7, 32);
    add_imm(1, 1, 0, 1, 1, n);
    add_imm(1, 1, 0, S0, 1, n);
    tbz(0, S0, 63, (int)(head - tr_cc));
    while (outs) {
        patch(out[--outs]);
    }
    mark_boundary(INSN_NORMAL);
}

static void emit_string(const Insn *in)
{
    int sz = in->sz, sub = in->sub, ls = log2sz(sz);
    if ((in->addr32 && !tr_compat) || in->addr16 || in->seg) {
        emit_fallback();
        return;
    }
    int sf = !tr_compat;
    uint32_t *start = tr_cc;
    uint32_t *skip = 0;
    if (in->rep && (sub == 0 || sub == 2)) {
        emit_bulk(in);
    } else if (in->rep) {
        /* Interrupts come here, after some elements. */
        mark_boundary(INSN_NORMAL);
    }
    if (in->rep) {
        skip = tr_cc;
        cbz(0, 1, 1, 0);
    }
    ldst(1, 8, S4, CPU_FIELD(df));
    if (ls) {
        lsl_imm(1, S4, S4, ls);
    }
    uint32_t *element = tr_cc;
    Addr rsi = { .base = 6 }, rdi = { .base = 7 };
    switch (sub) {
    case 0: /* movs */
        ldst(1, sz, S2, rsi);
        ldst(0, sz, S2, rdi);
        add_reg(sf, 0, 0, 6, 6, S4, 0);
        add_reg(sf, 0, 0, 7, 7, S4, 0);
        break;
    case 2: /* stos */
        ldst(0, sz, 0, rdi);
        add_reg(sf, 0, 0, 7, 7, S4, 0);
        break;
    case 3: /* lods */
        ldst(1, sz, S2, rsi);
        gpr_write(0, sz, false, S2);
        add_reg(sf, 0, 0, 6, 6, S4, 0);
        break;
    case 4: /* scas: rax minus [rdi] */
        ldst(1, sz, S0, rdi);
        add_reg(sf, 0, 0, 7, 7, S4, 0);
        alu_value(ALU_SUB, sz, S2, 0, S0);
        alu_flags(ALU_SUB, sz, F_ARITH, 0, S0, S2);
        break;
    case 1: /* cmps: [rsi] minus [rdi] */
        ldst(1, sz, S0, rsi);
        ldst(1, sz, S1, rdi);
        add_reg(sf, 0, 0, 6, 6, S4, 0);
        add_reg(sf, 0, 0, 7, 7, S4, 0);
        alu_value(ALU_SUB, sz, S2, S0, S1);
        alu_flags(ALU_SUB, sz, F_ARITH, S0, S1, S2);
        break;
    }
    if (in->rep) {
        add_imm(1, 1, 0, 1, 1, 1);
        if (sub == 1 || sub == 4) {
            b_cond(in->rep == 0xF3 ? 0 : 1, (int)(start - tr_cc));
        } else {
            /*
             * Registers are exact after every element, so a fault needs no
             * more than that. An interrupt waits for the instruction's first
             * word, which is its x86 boundary: back there every 16 elements,
             * so that one is never stepped towards for longer.
             */
            and_imm_w(S0, 1, 15);
            cbz(1, 0, S0, (int)(element - tr_cc));
            cbz(1, 1, 1, (int)(start - tr_cc));
        }
        patch(skip);
    }
}

/* ---- everything else ---- */
static void emit_mov(const Insn *in)
{
    int sz = in->sz;
    if (in->has_imm) {
        if (in->rm_reg || in->to_reg) {
            int rd = in->to_reg ? in->reg : in->rm;
            bool hi = in->to_reg ? in->high_reg : in->high_rm;
            if (sz == 8) {
                movimm(rd, (uint64_t)in->imm);
            } else if (sz == 4) {
                movimm(rd, (uint64_t)in->imm & 0xffffffffULL);
            } else {
                movimm(S0, (uint64_t)in->imm & (sz == 2 ? 0xffff : 0xff));
                gpr_write(rd, sz, hi, S0);
            }
        } else {
            Addr a = addr_prepare(in, sz);
            int v = XZR;
            uint64_t m = sz == 8 ? (uint64_t)in->imm
                                 : (uint64_t)in->imm & ((1ULL << (sz * 8)) - 1);
            if (m) {
                movimm(S0, m);
                v = S0;
            }
            ldst(0, sz, v, a);
        }
    } else if (in->rm_reg) {
        int src = gpr_read(in->to_reg ? in->rm : in->reg, sz,
                           in->to_reg ? in->high_rm : in->high_reg, S0);
        gpr_write(in->to_reg ? in->reg : in->rm, sz,
                  in->to_reg ? in->high_reg : in->high_rm, src);
    } else {
        Addr a = addr_prepare(in, sz);
        if (!in->to_reg) {
            int src = gpr_read(in->reg, sz, in->high_reg, S0);
            ldst(0, sz, src, a);
        } else if (sz >= 4) {
            ldst(1, sz, in->reg, a);
        } else {
            ldst(1, sz, S0, a);
            gpr_write(in->reg, sz, in->high_reg, S0);
        }
    }
}

static void emit_lea(const Insn *in)
{
    if (in->sz >= 4 && !in->addr16) {
        int dest = in->reg;
        int sf = (in->sz == 8) && !in->addr32 && !tr_compat;
        if (in->riprel) {
            emit_address(dest, in->next + in->disp);
            if (!sf) {
                mov_reg(0, dest, dest);
            }
            return;
        }
        int cur = in->no_base ? XZR : in->base;
        if (!in->no_index) {
            add_reg(sf, 0, 0, dest, cur, in->index, in->scale);
            cur = dest;
        }
        if (in->disp) {
            if (cur == XZR) {
                movimm(dest, sf ? (uint64_t)in->disp : (uint32_t)in->disp);
            } else {
                add_disp(sf, dest, cur, in->disp);
            }
            return;
        }
        if (cur == XZR) {
            mov_reg(sf, dest, XZR);
        } else if (cur != dest || !sf) {
            mov_reg(sf, dest, cur);
        }
        return;
    }
    Insn t = *in;
    t.seg = 0; /* lea ignores segment bases */
    gpr_write(in->reg, in->sz, false, addr_reg(&t));
}

static void emit_movx(const Insn *in)
{
    bool sx = in->op == OP_MOVSX;
    int rd = in->reg, sz = in->sz, ss = in->srcsz;
    if (in->rm_reg) {
        int src = gpr_read(in->rm, ss, in->high_rm, S0);
        if (sz >= 4) {
            if (!sx && ss == 4) {
                mov_reg(0, rd, src);
            } else if (sx) {
                bitfield(sz == 8, 0, rd, src, 0, ss * 8 - 1);
            } else {
                bitfield(0, 2, rd, src, 0, ss * 8 - 1);
            }
        } else {
            if (sx) {
                sext64(S0, src, ss);
            } else {
                uext(S0, src, ss);
            }
            gpr_write(rd, sz, false, S0);
        }
        return;
    }
    Addr a = addr_prepare(in, ss);
    if (sz >= 4) {
        ldst(sx ? (sz == 8 ? 2 : (ss == 4 ? 1 : 3)) : 1, ss, rd, a);
    } else {
        ldst(sx ? 2 : 1, ss, S0, a);
        gpr_write(rd, sz, false, S0);
    }
}

static void emit_xchg(const Insn *in)
{
    int sz = in->sz;
    if (in->rm_reg) {
        int a = gpr_read(in->rm, sz, in->high_rm, S0),
            b = gpr_read(in->reg, sz, in->high_reg, S1);
        mov_reg(1, S2, a);
        mov_reg(1, S3, b);
        gpr_write(in->rm, sz, in->high_rm, S3);
        gpr_write(in->reg, sz, in->high_reg, S2);
        return;
    }
    int addr = addr_reg(in);
    int src = gpr_read(in->reg, sz, in->high_reg, S1);
    lse(8, sz, src, S0, addr);
    gpr_write(in->reg, sz, in->high_reg, S0);
}

static void emit_xadd(const Insn *in, int live)
{
    int sz = in->sz;
    int src = gpr_read(in->reg, sz, in->high_reg, S1);
    if (in->rm_reg) {
        int d = gpr_read(in->rm, sz, in->high_rm, S3);
        mov_reg(1, S0, d);
        add_reg(1, 0, 0, S2, S0, src, 0);
        alu_flags(ALU_ADD, sz, live, S0, src, S2);
        /* destination last: xadd of a register with itself leaves the sum */
        gpr_write(in->reg, sz, in->high_reg, S0);
        gpr_write(in->rm, sz, in->high_rm, S2);
        return;
    }
    if (in->lock) {
        int addr = addr_reg(in);
        lse(0, sz, src, S0, addr);
        add_reg(1, 0, 0, S2, S0, src, 0);
    } else {
        Addr a = addr_prepare(in, sz);
        ldst(1, sz, S0, a);
        add_reg(1, 0, 0, S2, S0, src, 0);
        ldst(0, sz, S2, a);
    }
    alu_flags(ALU_ADD, sz, live, S0, src, S2);
    gpr_write(in->reg, sz, in->high_reg, S0);
}

/*
 * CASAL is only a barrier for a store before and a load after it if it
 * writes. For x86 a LOCK always is.
 */
static void failed_cas(const Insn *in)
{
    if (in->lock) {
        dmb(0xB);
    }
}

static void emit_cmpxchg(const Insn *in, int live)
{
    int sz = in->sz;
    int src = gpr_read(in->reg, sz, in->high_reg, S1);
    uext(S0, 0, sz);
    uext(S3, 0, sz); /* S3: accumulator, kept for the flags */
    if (in->rm_reg) {
        int d = gpr_read(in->rm, sz, in->high_rm, S2);
        mov_reg(1, S0, d); /* S0: old destination */
        uext(S0, S0, sz);
        logic_reg(1, 2, 0, S4, S0, S3);
        uint32_t *ne = tr_cc;
        cbz(1, 1, S4, 0);
        gpr_write(in->rm, sz, in->high_rm, src);
        uint32_t *done = tr_cc;
        b_rel(0);
        patch(ne);
        gpr_write(0, sz, false, S0);
        patch(done);
    } else {
        int addr = addr_reg(in);
        casal(sz, S0, src, addr);
        uext(S0, S0, sz);
        logic_reg(1, 2, 0, S4, S0, S3);
        uint32_t *eq = tr_cc;
        cbz(0, 1, S4, 0);
        failed_cas(in);
        gpr_write(0, sz, false, S0);
        patch(eq);
    }
    add_reg(1, 1, 0, S2, S3, S0, 0);
    alu_flags(ALU_CMP, sz, live, S3, S0, S2);
}

static void emit_cmpxchg8b(const Insn *in, int live)
{
    int addr = addr_reg(in);
    if (in->sz == 8) {
        ubfx(1, S4, addr, 0, 4);
        cbz(0, 1, S4, 2);
        svc(SVC_GP);
        mov_reg(1, S0, 0);
        mov_reg(1, S1, 2);
        mov_reg(1, S2, 3);
        mov_reg(1, S3, 1);
        /* caspal x16, x17, x22, x23, [addr] */
        E(0x4860FC00u | S0 << 16 | addr << 5 | S2);
        logic_reg(1, 2, 0, S4, S0, 0);
        logic_reg(1, 2, 0, S5, S1, 2);
        logic_reg(1, 1, 0, S4, S4, S5);
        clz(1, S5, S4);
        lsr_imm(1, S5, S5, 6);
        if (live & F_Z) {
            rmif(S5, 62, 4);
        }
        uint32_t *eq = tr_cc;
        cbz(0, 1, S4, 0);
        failed_cas(in);
        mov_reg(1, 0, S0);
        mov_reg(1, 2, S1);
        patch(eq);
        return;
    }
    mov_reg(0, S0, 0);
    logic_sh(1, 1, 0, S0, S0, 2, 0, 32);
    mov_reg(1, S1, S0);
    mov_reg(0, S2, 3);
    logic_sh(1, 1, 0, S2, S2, 1, 0, 32);
    casal(8, S0, S2, addr);
    logic_reg(1, 2, 0, S4, S0, S1);
    clz(1, S5, S4);
    lsr_imm(1, S5, S5, 6);
    if (live & F_Z) {
        rmif(S5, 62, 4);
    }
    uint32_t *eq = tr_cc;
    cbz(0, 1, S4, 0);
    failed_cas(in);
    mov_reg(0, 0, S0);
    lsr_imm(1, 2, S0, 32);
    patch(eq);
}

void emit_stack_move(int64_t delta)
{
    add_disp(!tr_compat, 4, 4, delta);
}

void emit_push_reg(int sz, int reg)
{
    if (tr_compat) { /* ESP wraps at 4 GB */
        add_imm(0, 1, 0, S4, 4, (uint32_t)sz);
        ldst(0, sz, reg, (Addr){ .base = S4 });
        mov_reg(0, 4, S4);
    } else {
        /* str reg, [x4, #-sz]! */
        E((uint32_t)log2sz(sz) << 30 | 0x38000C00u |
          ((uint32_t)-sz & 0x1ff) << 12 | 4 << 5 | reg);
    }
}

static void emit_push(const Insn *in)
{
    int sz = in->sz;
    int v;
    /*
     * a segment register, zero-extended as TCG writes it. Real parts may
     * write only 16 bits.
     */
    if (in->sub) {
        movimm(S0, (uint64_t)(in->sub - 1));
        svc(SVC_SEG_READ);
        v = S0;
    } else if (in->has_imm) {
        movimm(S0, (uint64_t)in->imm);
        v = S0;
    } else if (in->rm_reg) {
        v = in->rm;
        if (v == 4) {
            mov_reg(1, S0, 4);
            v = S0;
        }
    } else {
        ldst(1, sz, S0, addr_prepare(in, sz));
        v = S0;
    }
    emit_push_reg(sz, v);
}

static void emit_pusha(const Insn *in)
{
    /* edi at the lowest address */
    static const uint8_t order[8] = { 7, 6, 5, 4, 3, 2, 1, 0 };
    int sz = in->sz;
    /* through a scratch pointer: esp moves only after the last store */
    if (!in->sub) {
        add_imm(0, 1, 0, S0, 4, sz * 8);
        for (int i = 7; i >= 0; i--) {
            Addr a = { .base = S0, .imm = i * sz };
            ldst(0, sz, order[i], a);
        }
        mov_reg(0, 4, S0);
        return;
    }
    /*
     * Both ends first, which covers any page boundary in 32 bytes: no
     * register changes until no load can fault.
     */
    Addr top = { .base = 4, .imm = 7 * sz }, bottom = { .base = 4 };
    ldst(1, sz, XZR, top);
    ldst(1, sz, XZR, bottom);
    for (int i = 0; i < 8; i++) {
        if (order[i] == 4) {
            continue; /* the saved esp is dropped */
        }
        Addr a = { .base = 4, .imm = i * sz };
        if (sz == 4) {
            ldst(1, 4, order[i], a);
        } else {
            ldst(1, 2, S0, a);
            bfi(1, order[i], S0, 0, 16);
        }
    }
    add_imm(0, 0, 0, 4, 4, sz * 8);
}

static void emit_pop(const Insn *in)
{
    int sz = in->sz;
    if (in->rm_reg) {
        if (in->rm == 4) {
            Addr a = { .base = 4 };
            if (sz >= 4) {
                ldst(1, sz, 4, a);
            } else {
                ldst(1, 2, S0, a);
                emit_stack_move(2);
                bfi(1, 4, S0, 0, 16);
            }
            return;
        }
        if (sz == 8) {
            E(0xF8400400u | 8 << 12 | 4 << 5 | in->rm);
        } else {
            Addr a = { .base = 4 };
            ldst(1, sz, S0, a);
            gpr_write(in->rm, sz, false, S0);
            emit_stack_move(sz);
        }
        return;
    }
    /*
     * pop m: load, then the address is computed with rsp already
     * incremented; rsp itself moves after the store.
     */
    Addr s = { .base = 4 };
    ldst(1, sz, S2, s);
    Insn t = *in;
    add_imm(!tr_compat, 0, 0, S3, 4, sz);
    if (!t.no_base && t.base == 4) {
        t.base = S3;
    }
    int addr = addr_reg(&t);
    Addr d = { .base = addr };
    ldst(0, sz, S2, d);
    emit_stack_move(sz);
}

static void emit_bmi(const Insn *in, int live)
{
    int sf = in->sz == 8;
    int width = sf ? 64 : 32;
    int src = in->rm_reg ? in->rm : S0;
    if (!in->rm_reg) {
        ldst(1, in->sz, S0, addr_prepare(in, in->sz));
    }
    switch (in->sub) {
    case BMI_ANDN:
        /* dst = src & ~vvvv */
        logic_reg(sf, live ? 3 : 0, 1, in->reg, src, in->vvvv);
        if (live & F_C) {
            cfinv();
        }
        if (live & F_A) {
            mov_reg(0, R_AF, in->reg);
        }
        if (live & F_P) {
            mov_reg(0, R_PF, in->reg);
        }
        break;
    case BMI_BLSR:
    case BMI_BLSMSK:
    case BMI_BLSI:
        if (in->sub == BMI_BLSI) {
            add_reg(sf, 1, 0, S2, XZR, src, 0); /* -src */
            logic_reg(sf, 0, 0, S3, src, S2);   /* src & -src */
        } else {
            add_imm(sf, 1, 0, S2, src, 1); /* src - 1 */
            logic_reg(sf, in->sub == BMI_BLSR ? 0 : 2, 0, S3, src, S2);
        }
        if (live) {
            logic_reg(sf, 3, 0, XZR, S3, S3);
            if (live & F_C) {
                /*
                 * BLSR/BLSMSK: CF = (src == 0) -> ARM C = (src != 0)
                 * BLSI: CF = (src != 0) -> ARM C = (src == 0)
                 */
                cbz(in->sub == BMI_BLSI ? 1 : 0, sf, src, 2);
                cfinv();
            }
            if (live & F_A) {
                mov_reg(0, R_AF, S3);
            }
            if (live & F_P) {
                mov_reg(0, R_PF, S3);
            }
        }
        mov_reg(sf, in->vvvv, S3);
        break;
    case BMI_BZHI:
        ubfx(1, S1, in->vvvv, 0, 8);
        movimm(S2, ~0ULL);
        var_shift(1, 0, S2, S2, S1);
        logic_reg(sf, 0, 1, S3, src, S2);
        add_imm(1, 1, 1, XZR, S1, width); /* CS (cond 2) iff idx >= width */
        csel(sf, S3, src, S3, 2);
        if (live) {
            if (live & F_C) {
                cset(S4, 3); /* 1 iff idx < width (CF == 0 -> ARM C == 1) */
            }
            logic_reg(sf, 3, 0, XZR, S3, S3);
            if (live & F_C) {
                cbz(0, 0, S4, 2);
                cfinv();
            }
            if (live & F_A) {
                mov_reg(0, R_AF, S3);
            }
            if (live & F_P) {
                mov_reg(0, R_PF, S3);
            }
        }
        mov_reg(sf, in->reg, S3);
        break;
    case BMI_BEXTR:
        ubfx(1, S1, in->vvvv, 0, 8); /* start */
        ubfx(1, S2, in->vvvv, 8, 8); /* len */
        var_shift(sf, 1, S3, src, S1);
        add_imm(1, 1, 1, XZR, S1, width);
        csel(sf, S3, XZR, S3, 2); /* start >= width -> 0 */
        movimm(S4, ~0ULL);
        var_shift(1, 0, S4, S4, S2);
        logic_reg(sf, 0, 1, S5, S3, S4);
        add_imm(1, 1, 1, XZR, S2, width);
        csel(sf, S3, S3, S5, 2); /* len >= width -> keep S3 */
        if (live) {
            logic_reg(sf, 3, 0, XZR, S3, S3);
            if (live & F_C) {
                cfinv();
            }
            if (live & F_A) {
                mov_reg(0, R_AF, S3);
            }
            if (live & F_P) {
                mov_reg(0, R_PF, S3);
            }
        }
        mov_reg(sf, in->reg, S3);
        break;
    case BMI_MULX:
        if (sf) {
            mul(1, S2, 2, src);
            umulh(S3, 2, src);
            /* low half first; if reg == vvvv, high half wins */
            mov_reg(1, in->vvvv, S2);
            mov_reg(1, in->reg, S3);
        } else {
            ubfx(1, S1, 2, 0, 32);
            ubfx(1, S2, src, 0, 32);
            mul(1, S2, S1, S2);
            lsr_imm(1, S3, S2, 32);
            mov_reg(0, in->vvvv, S2);
            mov_reg(0, in->reg, S3);
        }
        break;
    case BMI_SHLX:
    case BMI_SHRX:
    case BMI_SARX:
        var_shift(sf,
                  in->sub == BMI_SHLX   ? 0
                  : in->sub == BMI_SHRX ? 1
                                        : 2,
                  in->reg, src, in->vvvv);
        break;
    case BMI_RORX:
        extr(sf, in->reg, src, src, (int)in->imm & (width - 1));
        break;
    case BMI_PEXT: {
        mov_reg(sf, S1, in->vvvv); /* src */
        mov_reg(sf, S2, src);      /* mask */
        mov_reg(1, S3, XZR);       /* res = 0 */
        movimm(S4, 1);             /* outbit = 1 */
        uint32_t *skip = tr_cc;
        cbz(0, 1, S2, 0);
        uint32_t *loop = tr_cc;
        add_reg(1, 1, 0, S5, XZR, S2, 0);
        logic_reg(1, 0, 0, S5, S2, S5); /* lsbit */
        logic_reg(1, 0, 0, S5, S1, S5); /* src & lsbit */
        cbz(0, 1, S5, 2);
        logic_reg(1, 1, 0, S3, S3, S4);
        lsl_imm(1, S4, S4, 1);
        add_imm(1, 1, 0, S5, S2, 1);
        logic_reg(1, 0, 0, S2, S2, S5);
        cbz(1, 1, S2, (int)(loop - tr_cc));
        patch(skip);
        mov_reg(sf, in->reg, S3);
        break;
    }
    case BMI_PDEP: {
        mov_reg(sf, S1, in->vvvv); /* src */
        mov_reg(sf, S2, src);      /* mask */
        mov_reg(1, S3, XZR);       /* res = 0 */
        uint32_t *skip = tr_cc;
        cbz(0, 1, S2, 0);
        uint32_t *loop = tr_cc;
        add_reg(1, 1, 0, S5, XZR, S2, 0);
        logic_reg(1, 0, 0, S5, S2, S5); /* lsbit */
        tbz(0, S1, 0, 2);
        logic_reg(1, 1, 0, S3, S3, S5);
        lsr_imm(1, S1, S1, 1);
        add_imm(1, 1, 0, S5, S2, 1);
        logic_reg(1, 0, 0, S2, S2, S5);
        cbz(1, 1, S2, (int)(loop - tr_cc));
        patch(skip);
        mov_reg(sf, in->reg, S3);
        break;
    }
    }
}

/* RFLAGS without what is in registers */
static Addr flags_field(void)
{
    return tr_user ? CPU_FIELD(rflags) : KERNEL_FIELD(rflags);
}

/*
 * Mostly the value is one that PUSHF has stored, so that beside the
 * arithmetic flags and DF only IF can be another. The monitor does the rest,
 * and gets the flags as they were, but for NZCV, which it takes from the new
 * value.
 */
static void emit_popf(const Insn *in)
{
    int sz = in->sz;
    uint32_t *slow[2], *done;
    ldst(1, sz, S0, (Addr){ .base = 4 });
    if (sz != 2) {
        ldst(1, 8, S1, flags_field());
        logic_reg(1, 2, 0, S2, S1, S0);
        movimm(S3, tr_user ? 0xCD5 : 0xED5); /* CF PF AF ZF SF DF OF, and IF */
        logic_reg(1, 0, 1, S2, S2, S3);
        slow[0] = tr_cc;
        cbz(1, 1, S2, 0);
        if (!tr_user) {
            ldst(1, 8, S2, KERNEL_FIELD(irq_waiting));
            slow[1] = tr_cc;
            cbz(1, 1, S2, 0);
            ubfx(1, S2, S0, 9, 1);
            bfi(1, S1, S2, 9, 1);
            ldst(0, 8, S1, KERNEL_FIELD(rflags));
        }
        rmif(S0, 4, 12); /* SF and ZF */
        rmif(S0, 63, 2);
        cfinv();
        rmif(S0, 11, 1);
        logic_reg(1, 1, 1, S1, XZR, S0);
        ubfx(1, R_PF, S1, 2, 1); /* 1 has odd parity */
        and_imm_w(S1, S0, 0x10);
        logic_reg(1, 2, 0, R_AF, R_PF, S1);
        ubfx(1, S1, S0, 10, 1);
        movimm(S2, 1);
        add_reg(1, 1, 0, S1, S2, S1, 1); /* 1, or -1 with DF */
        ldst(0, 8, S1, CPU_FIELD(df));
        emit_stack_move(sz);
        done = tr_cc;
        b_rel(0);
        patch(slow[0]);
        if (!tr_user) {
            patch(slow[1]);
        }
    }
    add_imm(1, 0, 0, S1, 4, sz);
    movimm(S2, (uint64_t)sz);
    svc_next(SVC_POPF, in);
    if (sz != 2) {
        patch(done);
    }
}

void emit_int(const Insn *in, int live)
{
    if (live & F_A) {
        /* AF is read as R_AF ^ R_PF, so R_PF must be current as well */
        live |= F_P;
    }
    int sz = in->sz;
    switch (in->op) {
    case OP_NOP:
        break;
    case OP_ALU:
        emit_alu(in, live);
        break;
    case OP_INCDEC:
        emit_incdec(in, live);
        break;
    case OP_NEG:
    case OP_NOT:
        emit_neg_not(in, live);
        break;
    case OP_SHIFT:
        emit_shift(in, live);
        break;
    case OP_SHD:
        emit_shd(in, live);
        break;
    case OP_MOV:
        emit_mov(in);
        break;
    case OP_LEA:
        emit_lea(in);
        break;
    case OP_MOVZX:
    case OP_MOVSX:
        emit_movx(in);
        break;
    case OP_XCHG:
        emit_xchg(in);
        break;
    case OP_XADD:
        emit_xadd(in, live);
        break;
    case OP_CMPXCHG:
        emit_cmpxchg(in, live);
        break;
    case OP_CMPXCHG8B:
        emit_cmpxchg8b(in, live);
        break;
    case OP_PUSH:
        emit_push(in);
        break;
    case OP_POP:
        emit_pop(in);
        break;
    case OP_PUSHA:
        emit_pusha(in);
        break;
    case OP_PUSHF:
        ldst(1, 8, S0, flags_field());
        call_stub(STUB_FLAGS);
        emit_push_reg(sz, S0);
        break;
    case OP_POPF:
        emit_popf(in);
        break;
    case OP_ENTER: {
        /*
         * All stores go below rsp through a scratch pointer; registers
         * change only after the last one.
         */
        int level = in->sub, size = (int)in->imm;
        Addr a = { .base = S0 };
        add_imm(!tr_compat, 1, 0, S0, 4, sz);
        ldst(0, sz, 5, a);
        mov_reg(1, S3, S0);
        for (int i = 1; i < level; i++) {
            Addr prev = { .base = 5, .imm = -(int64_t)i * sz };
            ldst(1, sz, S1, prev);
            add_imm(!tr_compat, 1, 0, S0, S0, sz);
            ldst(0, sz, S1, a);
        }
        if (level) {
            add_imm(!tr_compat, 1, 0, S0, S0, sz);
            ldst(0, sz, S3, a);
        }
        movimm(S2, (uint64_t)size);
        add_reg(!tr_compat, 1, 0, 4, S0, S2, 0);
        gpr_write(5, sz, false, S3);
        break;
    }
    case OP_LEAVE: {
        if (sz == 2) {
            emit_fallback();
            break;
        }
        Addr a = { .base = 5 };
        if (tr_compat) {
            ldst(1, 4, S0, a);
            add_imm(0, 0, 0, 4, 5, 4);
            mov_reg(0, 5, S0);
            break;
        }
        ldst(1, 8, S0, a);
        add_imm(1, 0, 0, 4, 5, 8);
        mov_reg(1, 5, S0);
        break;
    }
    case OP_MUL:
        emit_mul1(in, live);
        break;
    case OP_IMUL:
        emit_imul(in, live);
        break;
    case OP_DIV:
        emit_div(in);
        break;
    case OP_BT:
        emit_bt(in, live);
        break;
    case OP_BSF:
    case OP_BSR:
    case OP_POPCNT:
        emit_bitscan(in, live);
        break;
    case OP_TZCNT:
    case OP_LZCNT: {
        /*
         * as on a CPU without BMI1 and ABM, these encodings execute as
         * bsf and bsr
         */
        if (!tr_has_tzcnt) {
            Insn t = *in;
            t.op = in->op == OP_TZCNT ? OP_BSF : OP_BSR;
            emit_bitscan(&t, live);
            break;
        }
        if (!in->rm_reg) {
            ldst(1, sz, S0, addr_prepare(in, sz));
        }
        uext(S1, in->rm_reg ? in->rm : S0, sz);
        if (in->op == OP_TZCNT) {
            if (sz < 8) {
                movimm(S2, 1ULL << (sz * 8));
                logic_reg(1, 1, 0, S2, S1, S2);
                rbit(1, S2, S2);
            } else {
                rbit(1, S2, S1);
            }
            clz(1, S2, S2);
        } else {
            clz(1, S2, S1);
            if (sz < 8) {
                add_imm(1, 1, 0, S2, S2, 64 - sz * 8);
            }
        }
        if (live & (F_C | F_Z)) {
            /*
             * C holds exactly when the source is non-zero, and C is the
             * inverse of CF
             */
            add_imm(1, 1, 1, XZR, S1, 1);
            uext(S3, S2, sz);
            clz(1, S3, S3);
            lsr_imm(1, S3, S3, 6);
            rmif(S3, 62, 4); /* ZF: the result is zero */
        }
        gpr_write(in->reg, sz, false, S2);
        break;
    }
    case OP_BSWAP:
        if (sz == 8) {
            rev64(in->rm, in->rm);
        } else if (sz == 4) {
            rev32(0, in->rm, in->rm);
        } else {
            /*
             * The result with 16 bits is undefined.  Processors clear the low
             * word.
             */
            bfi(1, in->rm, XZR, 0, 16);
        }
        break;
    case OP_CBW:
        if (sz == 8) {
            sbfx(1, 0, 0, 0, 32);
        } else if (sz == 4) {
            sbfx(0, 0, 0, 0, 16);
        } else {
            sbfx(0, S0, 0, 0, 8);
            bfi(1, 0, S0, 0, 16);
        }
        break;
    case OP_CWD:
        if (sz == 8) {
            asr_imm(1, 2, 0, 63);
        } else if (sz == 4) {
            sbfx(0, S0, 0, 0, 32);
            asr_imm(0, 2, S0, 31);
        } else {
            sbfx(0, S0, 0, 0, 16);
            asr_imm(0, S0, S0, 15);
            bfi(1, 2, S0, 0, 16);
        }
        break;
    case OP_LAHF:
        movimm(S0, 2);
        call_stub(STUB_FLAGS);
        bfi(1, 0, S0, 8, 8);
        break;
    case OP_SAHF:
        ubfx(1, S0, 0, 8, 8);
        call_stub(STUB_SAHF);
        break;
    case OP_CMC:
        cfinv();
        break;
    case OP_CLC:
        movimm(S0, 2);
        rmif(S0, 0, 2);
        break;
    case OP_STC:
        rmif(XZR, 0, 2);
        break;
    case OP_CLD:
    case OP_STD:
        movimm(S0, in->op == OP_CLD ? 1 : ~0ULL);
        ldst(0, 8, S0, CPU_FIELD(df));
        break;
    case OP_CMOV: {
        int src = in->rm_reg ? in->rm : S0;
        if (!in->rm_reg) {
            ldst(1, sz, S0, addr_prepare(in, sz));
        }
        int acc = x86_to_arm_cc[in->cc];
        if (acc < 0) {
            emit_parity(S4);
            uint32_t *over = tr_cc;
            /* skip the move unless the condition holds */
            cbz(in->cc == 11, 0, S4, 0);
            gpr_write(in->reg, sz, false, src);
            /*
             * a 32-bit cmov zero-extends even when the move does not
             * happen
             */
            if (sz == 4) {
                b_rel(2);
                patch(over);
                mov_reg(0, in->reg, in->reg);
            } else {
                patch(over);
            }
        } else if (sz >= 4) {
            csel(sz == 8, in->reg, src, in->reg, acc);
        } else {
            csel(0, S1, src, in->reg, acc);
            bfi(1, in->reg, S1, 0, 16);
        }
        break;
    }
    case OP_SETCC: {
        int acc = x86_to_arm_cc[in->cc];
        if (acc < 0) {
            emit_parity(S0);
            if (in->cc == 11) {
                uint32_t one;
                logimm(1, 0, &one);
                logic_imm(0, 2, S0, S0, one);
            }
        } else {
            cset(S0, acc);
        }
        if (in->rm_reg) {
            gpr_write(in->rm, 1, in->high_rm, S0);
        } else {
            ldst(0, 1, S0, addr_prepare(in, 1));
        }
        break;
    }
    case OP_STRING:
        emit_string(in);
        break;
    case OP_XLAT:
        if ((in->addr32 && !tr_compat) || in->addr16 || in->seg) {
            emit_fallback();
            break;
        }
        ubfx(0, S0, 0, 0, 8);
        if (tr_compat) {
            add_reg(0, 0, 0, S0, 3, S0, 0);
            E(0x39400000u | S0 << 5 | S0); /* ldrb w16, [x16] */
        } else {
            /* ldrb w16, [x3, x16] */
            E(0x38606800u | S0 << 16 | 3 << 5 | S0);
        }
        bfi(1, 0, S0, 0, 8);
        break;
    case OP_CRC32: {
        int width = in->srcsz ? in->srcsz : sz, src = S0;
        if (in->rm_reg) {
            src = gpr_read(in->rm, width, in->high_rm, S0);
        } else {
            ldst(1, width, S0, addr_prepare(in, width));
        }
        int size = width == 1 ? 0 : width == 2 ? 1 : width == 4 ? 2 : 3;
        /* crc32c, which is the polynomial x86's crc32 uses */
        E((width == 8 ? 0x9AC05000u : 0x1AC05000u) | (uint32_t)src << 16 |
          (uint32_t)size << 10 | (uint32_t)in->reg << 5 | S2);
        gpr_write(in->reg, 4, false, S2);
        break;
    }
    case OP_MOVBE: {
        Addr a = addr_prepare(in, sz);
        if (in->to_reg) {
            ldst(1, sz, S0, a);
            if (sz == 8) {
                rev64(S0, S0);
            } else if (sz == 4) {
                rev32(0, S0, S0);
            } else {
                rev16w(S0, S0);
            }
            gpr_write(in->reg, sz, false, S0);
        } else {
            if (sz == 8) {
                rev64(S0, in->reg);
            } else if (sz == 4) {
                rev32(0, S0, in->reg);
            } else {
                rev16w(S0, in->reg);
            }
            ldst(0, sz, S0, a);
        }
        break;
    }
    case OP_BMI:
        emit_bmi(in, live);
        break;
    case OP_FENCE:
        if (in->sub == 2) {
            /*
             * dsb ishld: lfence waits, where a dmb only orders. The isb
             * of an rdtsc then does the rest.
             */
            E(0xD503399Fu);
        } else {
            dmb(in->sub == 0 ? 0xB : 0xA);
        }
        break;
    case OP_PREFETCH:
        break; /* prefetch never faults */
    case OP_CLFLUSH: {
        Addr a = addr_prepare(in, 1);
        /*
         * Nothing to do for coherent memory, but it faults like a load.  For
         * the memory of a device see mmio_emulate().
         */
        ldst(1, 1, XZR, a);
        break;
    }
    default:
        emit_fallback();
    }
}
