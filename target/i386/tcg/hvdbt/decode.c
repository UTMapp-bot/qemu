/*
 * Hybrid Hypervisor, the x86 decoder
 *
 * Copyright (c) 2026 nfzerox
 * SPDX-License-Identifier: MIT
 */
/*
 * x86-64 decoder. Anything outside the supported set becomes OP_BAD or
 * OP_UD, which only stops if it is reached.
 */
#include "qemu/osdep.h"
#include "translate.h"

const signed char x86_to_arm_cc[16] = { 6, 7, 3,  2,  0,  1,  9,  8,
                                        4, 5, -1, -1, 11, 10, 13, 12 };
const uint8_t cc_reads[16] = {
    F_V, F_V, F_C, F_C, F_Z,       F_Z,       F_C | F_Z,       F_C | F_Z,
    F_N, F_N, F_P, F_P, F_N | F_V, F_N | F_V, F_N | F_V | F_Z, F_N | F_V | F_Z
};

static void set_bad(Insn *in)
{
    in->op = OP_BAD;
    in->reads = F_ARITH;
    in->writes = 0;
}

/*
 * 16-bit addressing, which is 67h in compatibility mode: bx, si, di, bp
 * only. The emitter wraps the sum at 16 bits.
 */
static const uint8_t *modrm16(Insn *in, int mod, int rm, const uint8_t *p)
{
    static const uint8_t base[8] = { 3, 3, 5, 5, 6, 7, 5, 3 },
                         index[8] = { 6, 7, 6, 7 };
    if (rm < 4) {
        in->no_index = false;
        in->index = index[rm];
    }
    if (mod == 0 && rm == 6) {
        in->no_base = true;
        in->disp = *(uint16_t *)p;
        return p + 2;
    }
    in->base = base[rm];
    if (mod == 1) {
        in->disp = *(int8_t *)p;
        return p + 1;
    }
    if (mod == 2) {
        in->disp = *(uint16_t *)p;
        return p + 2;
    }
    return p;
}

/*
 * Whether the helper has this x87 instruction. It does not have most
 * transcendental functions, which TCG approximates and nothing needs to be
 * fast, nor what the 287 had or is undocumented, where TCG knows best what a
 * CPU does.
 */
static bool x87_known(int esc, uint8_t m)
{
    uint8_t r = m & 0xF8;
    if (m < 0xC0) {
        return true;
    }
    switch (esc) {
    case 1:
        if (m >= 0xE0) {
            return !strchr("\xE2\xE3\xE6\xE7\xEF\xF0\xF1\xF2\xF3\xF9\xFB", m);
        }
        return r == 0xC0 || r == 0xC8 || m == 0xD0;
    case 2:
        return m < 0xE0 || m == 0xE9;
    case 3:
        return m < 0xE0 || m == 0xE2 || m == 0xE3 || (m >= 0xE8 && m < 0xF8);
    case 4:
        return r != 0xD0 && r != 0xD8;
    case 5:
        return r != 0xC8 && r < 0xF0;
    case 6:
        return r == 0xC0 || r == 0xC8 || m == 0xD9 || r >= 0xE0;
    case 7:
        return m == 0xE0 || (m >= 0xE8 && m < 0xF8);
    default:
        return true;
    }
}

/*
 * The forms in which SSE, MMX and AVX opcodes exist: with which mandatory
 * prefixes, and what else has to be so.  TCG gets all others.  It knows whether
 * the CPU of the guest has them.
 */
#define P0  (1 << 0)
#define P66 (1 << 1)
#define PF3 (1 << 2)
#define PF2 (1 << 3)
#define P1  (P0 | P66)
#define PS  (P0 | P66 | PF3 | PF2)
#define M   (1 << 4)        /* the operand is in memory */
#define R   (1 << 5)        /* it is a register */
#define L0  (1 << 6)        /* VEX.L is 0 */
#define L1  (1 << 7)
#define W0  (1 << 8)        /* VEX.W is 0 */
#define W1  (1 << 9)
#define V0  (1 << 10)       /* VEX.vvvv is not used */
#define VS  (1 << 11)       /* only the scalar forms use VEX.vvvv */

static const uint8_t sse_forms[256] = {
    [0x10 ... 0x12] = PS,
    [0x13] = P1 | M,
    [0x14 ... 0x15] = P1,
    [0x16] = P1 | PF3,
    [0x17] = P1 | M,
    [0x28 ... 0x29] = P1,
    [0x2a] = PS,
    [0x2b] = P1 | M,
    [0x2c ... 0x2d] = PS,
    [0x2e ... 0x2f] = P1,
    [0x50] = P1 | R,
    [0x51] = PS,
    [0x52 ... 0x53] = P0 | PF3,
    [0x54 ... 0x57] = P1,
    [0x58 ... 0x5a] = PS,
    [0x5b] = P1 | PF3,
    [0x5c ... 0x5f] = PS,
    [0x60 ... 0x6b] = P1,
    [0x6c ... 0x6d] = P66,
    [0x6e] = P1,
    [0x6f] = P1 | PF3,
    [0x70] = PS,
    [0x71 ... 0x73] = P1 | R,
    [0x74 ... 0x76] = P1,
    [0x77] = P0,
    [0x7c ... 0x7d] = P66 | PF2,
    [0x7e ... 0x7f] = P1 | PF3,
    [0xc2] = PS,
    [0xc4] = P1,
    [0xc5] = P1 | R,
    [0xc6] = P1,
    [0xd0] = P66 | PF2,
    [0xd1 ... 0xd5] = P1,
    [0xd6] = P66 | PF3 | PF2,
    [0xd7] = P1 | R,
    [0xd8 ... 0xe5] = P1,
    [0xe6] = P66 | PF3 | PF2,
    [0xe7] = P1 | M,
    [0xe8 ... 0xef] = P1,
    [0xf0] = PF2 | M,
    [0xf1 ... 0xf6] = P1,
    [0xf7] = P1 | R,
    [0xf8 ... 0xfe] = P1,
};

/* The maps 0F, 0F 38 and 0F 3A */
static const uint16_t vex_forms[3][256] = {
    {
        [0x10 ... 0x11] = PS | VS,
        [0x12] = PS,
        [0x13] = P1 | L0 | V0 | M,
        [0x14 ... 0x15] = P1,
        [0x16] = P1 | PF3,
        [0x17] = P1 | L0 | V0 | M,
        [0x28 ... 0x29] = P1 | V0,
        [0x2a] = PF3 | PF2,
        [0x2b] = P1 | V0 | M,
        [0x2c ... 0x2d] = PF3 | PF2 | V0,
        [0x2e ... 0x2f] = P1 | V0,
        [0x50] = P1 | V0 | R,
        [0x51] = PS | VS,
        [0x52 ... 0x53] = P0 | PF3 | VS,
        [0x54 ... 0x57] = P1,
        [0x58 ... 0x59] = PS,
        [0x5a] = PS | VS,
        [0x5b] = P1 | PF3 | V0,
        [0x5c ... 0x5f] = PS,
        [0x60 ... 0x6d] = P66,
        [0x6e] = P66 | L0 | V0,
        [0x6f] = P66 | PF3 | V0,
        [0x70] = P66 | PF3 | PF2 | V0,
        [0x71 ... 0x73] = P66 | R,
        [0x74 ... 0x76] = P66,
        [0x77] = P0 | V0,
        [0x7c ... 0x7d] = P66 | PF2,
        [0x7e] = P66 | PF3 | L0 | V0,
        [0x7f] = P66 | PF3 | V0,
        [0xc2] = PS,
        [0xc4] = P66 | L0,
        [0xc5] = P66 | L0 | V0 | R,
        [0xc6] = P1,
        [0xd0] = P66 | PF2,
        [0xd1 ... 0xd5] = P66,
        [0xd6] = P66 | L0 | V0,
        [0xd7] = P66 | V0 | R,
        [0xd8 ... 0xe5] = P66,
        [0xe6] = P66 | PF3 | PF2 | V0,
        [0xe7] = P66 | V0 | M,
        [0xe8 ... 0xef] = P66,
        [0xf0] = PF2 | V0 | M,
        [0xf1 ... 0xf6] = P66,
        [0xf7] = P66 | L0 | V0 | R,
        [0xf8 ... 0xfe] = P66,
    },
    {
        [0x00 ... 0x0b] = P66,
        [0x0c ... 0x0d] = P66 | W0,
        [0x0e ... 0x0f] = P66 | W0 | V0,
        [0x13] = P66 | W0 | V0,
        [0x16] = P66 | L1 | W0,
        [0x17] = P66 | V0,
        [0x18] = P66 | W0 | V0,
        [0x19] = P66 | L1 | W0 | V0,
        [0x1a] = P66 | L1 | W0 | V0 | M,
        [0x1c ... 0x1e] = P66 | V0,
        [0x20 ... 0x25] = P66 | V0,
        [0x28 ... 0x29] = P66,
        [0x2a] = P66 | V0 | M,
        [0x2b] = P66,
        [0x2c ... 0x2f] = P66 | W0 | M,
        [0x30 ... 0x35] = P66 | V0,
        [0x36] = P66 | L1 | W0,
        [0x37 ... 0x40] = P66,
        [0x41] = P66 | L0 | V0,
        [0x45] = P66,
        [0x46] = P66 | W0,
        [0x47] = P66,
        [0x58 ... 0x59] = P66 | W0 | V0,
        [0x5a] = P66 | L1 | W0 | V0 | M,
        [0x78 ... 0x79] = P66 | W0 | V0,
        [0x8c] = P66 | M,
        [0x8e] = P66 | M,
        [0x90 ... 0x93] = P66 | M,
        [0x96 ... 0x9f] = P66,
        [0xa6 ... 0xaf] = P66,
        [0xb6 ... 0xbf] = P66,
        [0xdb] = P66 | L0 | V0,
        [0xdc ... 0xdf] = P66,
    },
    {
        [0x00 ... 0x01] = P66 | L1 | W1 | V0,
        [0x02] = P66 | W0,
        [0x04 ... 0x05] = P66 | W0 | V0,
        [0x06] = P66 | L1 | W0,
        [0x08 ... 0x09] = P66 | V0,
        [0x0a ... 0x0f] = P66,
        [0x14 ... 0x17] = P66 | L0 | V0,
        [0x18] = P66 | L1 | W0,
        [0x19] = P66 | L1 | W0 | V0,
        [0x1d] = P66 | W0 | V0,
        [0x20 ... 0x22] = P66 | L0,
        [0x38] = P66 | L1 | W0,
        [0x39] = P66 | L1 | W0 | V0,
        [0x40] = P66,
        [0x41] = P66 | L0,
        [0x42] = P66,
        [0x44] = P66 | L0,
        [0x46] = P66 | L1 | W0,
        [0x4a ... 0x4c] = P66 | W0,
        [0x60 ... 0x63] = P66 | L0 | V0,
        [0xdf] = P66 | L0 | V0,
    }
};

static uint32_t prefix_bit(uint8_t prefix)
{
    return prefix == 0x66 ? P66 : prefix == 0xF3 ? PF3 :
           prefix == 0xF2 ? PF2 : P0;
}

/* Also sets in->unary. */
static bool form_matches(Insn *in, uint32_t form)
{
    uint32_t prefix = prefix_bit(in->pfx);
    bool vvvv_used = !(form & V0);

    if (!(form & prefix) || (form & (in->rm_reg ? M : R))) {
        return false;
    }
    if (in->vex_map <= 1 && in->opc >= 0x71 && in->opc <= 0x73) {
        /* Shifts by an immediate: by bits, and of XMM registers by bytes */
        uint32_t subs = in->opc != 0x73 ? 0x54 : prefix == P66 ? 0xcc : 0x44;

        if (!(subs >> (in->reg & 7) & 1)) {
            return false;
        }
    }
    if (in->op == OP_SSE) {
        /* MOVLPD, MOVHPD, and MOVDQ2Q, MOVQ2DQ */
        return !((in->opc == 0x12 || in->opc == 0x16) && prefix == P66 &&
                 in->rm_reg) &&
               !(in->opc == 0xD6 && prefix != P66 && !in->rm_reg);
    }
    if (in->vex_map == 1 && (in->opc == 0x12 || in->opc == 0x16)) {
        /* A half of a register is replaced, or MOVSLDUP and the like. */
        if ((prefix & P1) && (in->vex_l || (prefix == P66 && in->rm_reg))) {
            return false;
        }
        vvvv_used = prefix & P1;
    }
    if (form & VS) {
        vvvv_used = (prefix & (PF3 | PF2)) &&
                    (in->rm_reg || (in->opc & ~1) != 0x10);
    }
    in->unary = !vvvv_used;
    return !(form & (in->vex_l ? L0 : L1)) &&
           !(form & (in->vex_w ? W0 : W1)) && (vvvv_used || !in->vvvv);
}

#undef M
#undef R

static void decode_inner(uint64_t rip, Insn *in, const uint8_t *b)
{
    const uint8_t *p = b;
    int rex = 0, sz = 4;
    bool has_rex = false, p66 = false;
    uint8_t last_mand = 0;
    in->addr32 = tr_compat;
    for (;; p++) {
        if (p - b > 14) {
            set_bad(in);
            return;
        }
        uint8_t c = *p;
        if (c == 0x66) {
            p66 = true;
            sz = 2;
        } else if (c == 0x2E || c == 0x36 || c == 0x3E || c == 0x26) {
            if (tr_compat) {
                in->seg = 0; /* flat, and the last one counts */
            }
        } else if (c == 0x64) {
            in->seg = 1;
        } else if (c == 0x65) {
            in->seg = 2;
        } else if (c == 0x67) {
            in->addr32 = true;
            in->addr16 = tr_compat;
        } else if (c == 0xF0) {
            in->lock = true;
        } else if (c == 0xF2 || c == 0xF3) {
            in->rep = c;
            last_mand = c;
        } else {
            break;
        }
    }
    /* in 32-bit code these are inc and dec */
    if (!tr_compat && (*p & 0xF0) == 0x40) {
        rex = *p++ & 15;
        has_rex = true;
    }
    if (rex & 8) {
        sz = 8;
    }
    int w = sz;
    const int stack_w = sz == 2 ? 2 : tr_compat ? 4 : 8;
    uint8_t opc = *p++;
    bool two = false;
    if (opc == 0x0F) {
        two = true;
        opc = *p++;
    }

#define MODRM()                                                                \
    do {                                                                       \
        uint8_t m_ = *p++;                                                     \
        int mod_ = m_ >> 6, rm_ = m_ & 7;                                      \
        in->reg = ((m_ >> 3) & 7) | ((rex & 4) << 1);                          \
        if (mod_ == 3) {                                                       \
            in->rm_reg = true;                                                 \
            in->rm = rm_ | ((rex & 1) << 3);                                   \
            break;                                                             \
        }                                                                      \
        in->memop = true;                                                      \
        in->no_index = true;                                                   \
        if (in->addr16) {                                                      \
            p = modrm16(in, mod_, rm_, p);                                     \
            break;                                                             \
        }                                                                      \
        if (tr_compat && rm_ == 5 &&                                           \
            mod_ == 0) { /* no rip-relative form: an absolute address */       \
            in->no_base = true;                                                \
            in->disp = *(int32_t *)p;                                          \
            p += 4;                                                            \
            break;                                                             \
        }                                                                      \
        if (rm_ == 4) {                                                        \
            uint8_t s_ = *p++;                                                 \
            int idx_ = ((s_ >> 3) & 7) | ((rex & 2) << 2), bs_ = s_ & 7;       \
            if (idx_ != 4) {                                                   \
                in->no_index = false;                                          \
                in->index = idx_;                                              \
                in->scale = s_ >> 6;                                           \
            }                                                                  \
            if (bs_ == 5 && mod_ == 0) {                                       \
                in->no_base = true;                                            \
                in->disp = *(int32_t *)p;                                      \
                p += 4;                                                        \
            } else                                                             \
                in->base = bs_ | ((rex & 1) << 3);                             \
        } else if (rm_ == 5 && mod_ == 0) {                                    \
            in->riprel = true;                                                 \
            in->disp = *(int32_t *)p;                                          \
            p += 4;                                                            \
        } else                                                                 \
            in->base = rm_ | ((rex & 1) << 3);                                 \
        if (mod_ == 1) {                                                       \
            in->disp = *(int8_t *)p;                                           \
            p++;                                                               \
        } else if (mod_ == 2) {                                                \
            in->disp = *(int32_t *)p;                                          \
            p += 4;                                                            \
        }                                                                      \
    } while (0)
#define IMM(n)                                                                 \
    do {                                                                       \
        in->has_imm = true;                                                    \
        if ((n) == 1) {                                                        \
            in->imm = *(int8_t *)p;                                            \
            p += 1;                                                            \
        } else if ((n) == 2) {                                                 \
            in->imm = *(int16_t *)p;                                           \
            p += 2;                                                            \
        } else if ((n) == 4) {                                                 \
            in->imm = *(int32_t *)p;                                           \
            p += 4;                                                            \
        } else {                                                               \
            in->imm = *(int64_t *)p;                                           \
            p += 8;                                                            \
        }                                                                      \
    } while (0)
#define IMMSZ(s) ((s) == 8 ? 4 : (s))
#define BADUD()                                                                \
    do {                                                                       \
        in->op = OP_UD;                                                        \
    } while (0)
    /*
     * A byte-register number 4-7 without any REX prefix means ah, ch, dh,
     * bh.
     */
#define MARK_HIGH()                                                            \
    do {                                                                       \
        if (w == 1 && !has_rex) {                                              \
            if (in->reg >= 4 && in->reg <= 7)                                  \
                in->high_reg = true;                                           \
            if (in->rm_reg && in->rm >= 4 && in->rm <= 7)                      \
                in->high_rm = true;                                            \
        }                                                                      \
    } while (0)

    if (!two) {
        if (tr_compat && opc >= 0x40 && opc <= 0x4F) {
            in->op = OP_INCDEC;
            in->sub = opc >= 0x48;
            in->writes = F_V | F_Z | F_N | F_P | F_A;
            in->rm_reg = true;
            in->rm = opc & 7;
        } else if (tr_compat &&
                   (opc == 0x06 || opc == 0x0E || opc == 0x16 || opc == 0x1E)) {
            in->op = OP_PUSH;
            in->sub = (opc >> 3) + 1;
            w = stack_w;
        } else if (tr_compat && (opc == 0x07 || opc == 0x17 || opc == 0x1F)) {
            in->op = OP_MOV_SEG;
            in->pop_seg = true;
            in->sub = opc >> 3;
            w = stack_w;
        } else if (tr_compat && (opc == 0x60 || opc == 0x61)) {
            in->op = OP_PUSHA;
            in->sub = opc & 1;
            in->memop = true;
        } else if (tr_compat && opc >= 0xA0 && opc <= 0xA3) { /* moffs */
            w = (opc & 1) ? sz : 1;
            in->op = OP_MOV;
            in->memop = true;
            in->no_base = true;
            in->to_reg = opc < 0xA2;
            if (in->addr16) {
                in->disp = *(uint16_t *)p;
                p += 2;
            } else {
                in->disp = *(int32_t *)p;
                p += 4;
            }
            /*
             * moffs: JavaScript's baseline code stores to fixed addresses this
             * way
             */
        } else if (!tr_compat && opc >= 0xA0 && opc <= 0xA3 && !in->seg &&
                   !in->addr32) {
            w = (opc & 1) ? sz : 1;
            in->op = OP_MOV;
            in->memop = true;
            in->no_base = in->no_index = true;
            in->to_reg = opc < 0xA2;
            in->disp = *(int64_t *)p;
            p += 8;
        } else if (tr_compat && (opc == 0x9A || opc == 0xEA)) {
            in->op = OP_FAR;
            in->sub = opc == 0x9A ? 1 : 2;
            in->memop = true;
            in->reads = F_ARITH;
            in->has_imm = true;
            in->imm = sz == 2 ? *(uint16_t *)p : *(uint32_t *)p;
            p += sz;
            in->disp = *(uint16_t *)p;
            p += 2;
        } else if (tr_compat && opc == 0x63) {
            set_bad(in);
        } else if (tr_compat &&
                   (opc == 0x27 || opc == 0x2F || opc == 0x37 || opc == 0x3F ||
                    opc == 0xD4 || opc == 0xD5 || opc == 0xD6)) {
            set_bad(in);
        } else if (tr_compat && (opc == 0x62 || opc == 0xCE)) {
            set_bad(in);
        } else if (tr_compat && (opc == 0xC4 || opc == 0xC5) &&
                   (*p >> 6) != 3) {
            set_bad(in);
        } else if (opc < 0x40 && (opc & 7) < 6) {
            int form = opc & 7;
            in->op = OP_ALU;
            in->sub = opc >> 3;
            in->writes = F_ARITH;
            if (in->sub == ALU_ADC || in->sub == ALU_SBB) {
                in->reads = F_C;
            }
            w = (form & 1) ? sz : 1;
            if (form < 4) {
                MODRM();
                in->to_reg = form >= 2;
                MARK_HIGH();
            } else {
                in->rm_reg = true;
                in->to_reg = false;
                IMM(IMMSZ(w));
            }
        } else if (opc >= 0x50 && opc <= 0x5F) {
            in->op = opc < 0x58 ? OP_PUSH : OP_POP;
            in->rm_reg = true;
            in->rm = (opc & 7) | ((rex & 1) << 3);
            w = stack_w;
        } else if (opc == 0x63) {
            MODRM();
            in->op = OP_MOVSX;
            in->srcsz = sz == 2 ? 2 : 4;
        } else if (opc == 0x68 || opc == 0x6A) {
            in->op = OP_PUSH;
            w = stack_w;
            IMM(opc == 0x6A ? 1 : (sz == 2 ? 2 : 4));
        } else if (opc == 0x69 || opc == 0x6B) {
            MODRM();
            in->op = OP_IMUL;
            in->writes = F_ARITH;
            IMM(opc == 0x6B ? 1 : IMMSZ(sz));
        } else if (opc >= 0x70 && opc <= 0x7F) {
            in->op = OP_JCC;
            in->cc = opc & 15;
            in->reads = cc_reads[in->cc];
            IMM(1);
        } else if (opc == 0x80 || opc == 0x81 || opc == 0x83 ||
                   (tr_compat && opc == 0x82)) {
            w = opc == 0x80 || opc == 0x82 ? 1 : sz;
            MODRM();
            in->op = OP_ALU;
            in->sub = in->reg & 7;
            in->writes = F_ARITH;
            if (in->sub == ALU_ADC || in->sub == ALU_SBB) {
                in->reads = F_C;
            }
            IMM(opc == 0x81 ? IMMSZ(w) : 1);
            in->reg = 0;
            MARK_HIGH();
            in->high_reg = false;
        } else if (opc == 0x84 || opc == 0x85) {
            w = opc == 0x84 ? 1 : sz;
            MODRM();
            in->op = OP_ALU;
            in->sub = ALU_TEST;
            in->writes = F_ARITH;
            in->to_reg = false;
            MARK_HIGH();
        } else if (opc == 0x86 || opc == 0x87) {
            w = opc == 0x86 ? 1 : sz;
            MODRM();
            in->op = OP_XCHG;
            MARK_HIGH();
        } else if (opc >= 0x88 && opc <= 0x8B) {
            w = (opc & 1) ? sz : 1;
            MODRM();
            in->op = OP_MOV;
            in->to_reg = opc & 2;
            MARK_HIGH();
        } else if (opc == 0x8C || opc == 0x8E) {
            MODRM();
            in->op = OP_MOV_SEG;
            in->to_reg = opc == 0x8C;
            in->sub = in->reg & 7;
            if (in->sub > 5) {
                BADUD();
            }
            w = in->rm_reg ? sz : 2;
        } else if (opc == 0x8D) {
            MODRM();
            if (in->rm_reg) {
                BADUD();
            } else {
                in->op = OP_LEA;
                in->memop = false;
            }
        } else if (opc == 0x8F) {
            MODRM();
            if ((in->reg & 7) != 0) {
                set_bad(in);
            } else {
                in->op = OP_POP;
                w = stack_w;
            }
        } else if (opc >= 0x90 && opc <= 0x97) {
            if (opc == 0x90 && !(rex & 1)) {
                in->op = OP_NOP; /* also pause with F3 */
                in->rep = 0;
            } else {
                in->op = OP_XCHG;
                in->rm_reg = true;
                in->rm = 0;
                in->reg = (opc & 7) | ((rex & 1) << 3);
            }
        } else if (opc == 0x98) {
            in->op = OP_CBW;
        } else if (opc == 0x99) {
            in->op = OP_CWD;
        } else if (opc == 0x9B) {
            in->op = OP_X87; /* fwait, with no modrm byte */
            in->sub = 8;
            in->rm_reg = true;
            in->reads = F_ARITH;
        } else if (opc == 0x9C) {
            in->op = OP_PUSHF;
            in->memop = true;
            in->reads = F_ARITH;
            w = stack_w;
        } else if (opc == 0x9D) {
            in->op = OP_POPF;
            in->memop = true;
            in->writes = F_ARITH;
            w = stack_w;
        } else if (opc == 0x9E) {
            in->op = OP_SAHF;
            in->writes = F_C | F_Z | F_N | F_P | F_A;
        } else if (opc == 0x9F) {
            in->op = OP_LAHF;
            in->reads = F_C | F_Z | F_N | F_P | F_A;
        } else if (opc >= 0xA4 && opc <= 0xA7) {
            in->op = OP_STRING;
            in->sub = (opc >> 1) & 1;
            w = (opc & 1) ? sz : 1;
            in->memop = true;
        } else if (opc == 0xA8 || opc == 0xA9) {
            w = opc == 0xA8 ? 1 : sz;
            in->rm_reg = true;
            IMM(IMMSZ(w));
            in->op = OP_ALU;
            in->sub = ALU_TEST;
            in->writes = F_ARITH;
        } else if (opc >= 0xAA && opc <= 0xAF) {
            in->op = OP_STRING;
            in->sub = 2 + ((opc - 0xAA) >> 1);
            w = (opc & 1) ? sz : 1;
            in->memop = true;
        } else if (opc >= 0xB0 && opc <= 0xB7) {
            in->op = OP_MOV;
            in->to_reg = true;
            in->rm_reg = true;
            w = 1;
            in->reg = (opc & 7) | ((rex & 1) << 3);
            if (!has_rex && (opc & 7) >= 4) {
                in->high_reg = true;
            }
            IMM(1);
        } else if (opc >= 0xB8 && opc <= 0xBF) {
            in->op = OP_MOV;
            in->to_reg = true;
            in->rm_reg = true;
            in->reg = (opc & 7) | ((rex & 1) << 3);
            IMM(sz);
        } else if (opc == 0xC0 || opc == 0xC1 || (opc >= 0xD0 && opc <= 0xD3)) {
            w = (opc & 1) ? sz : 1;
            MODRM();
            in->op = OP_SHIFT;
            in->sub = in->reg & 7;
            in->reg = 0;
            MARK_HIGH();
            in->high_reg = false;
            bool rot = in->sub < SH_SHL,
                 thru = in->sub == SH_RCL || in->sub == SH_RCR;
            if (opc >= 0xD2) {
                in->by_cl = true;
                /* a zero count leaves every flag as it was */
                in->reads = F_ARITH;
                in->writes = 0;
            } else {
                in->has_imm = true;
                if (opc <= 0xC1) {
                    in->imm = *p++;
                } else {
                    in->imm = 1;
                }
                in->imm &= w == 8 ? 63 : 31;
                if (thru) {
                    in->reads = F_C;
                }
                if (in->imm) {
                    in->writes = rot ? (F_C | F_V) : F_ARITH;
                }
            }
        } else if (opc == 0xC2) {
            in->op = OP_RET;
            in->memop = true;
            in->has_imm = true;
            in->imm = *(uint16_t *)p;
            p += 2;
        } else if (opc == 0xC3) {
            in->op = OP_RET;
            in->memop = true;
            in->rep = 0; /* rep ret */
        } else if (opc == 0xC6 || opc == 0xC7) {
            w = opc == 0xC6 ? 1 : sz;
            MODRM();
            if ((in->reg & 7) != 0) {
                set_bad(in);
            } else {
                in->op = OP_MOV;
                in->reg = 0;
                IMM(IMMSZ(w));
                MARK_HIGH();
                in->high_reg = false;
            }
        } else if (opc == 0xC9) {
            in->op = OP_LEAVE;
            in->memop = true;
        } else if (opc == 0xCC) {
            in->op = OP_INT3;
        } else if (opc == 0xCD) {
            in->op = OP_INT;
            in->imm = *p++;
        } else if (opc == 0xCF) {
            in->op = OP_IRET;
            in->memop = true;
            in->writes = F_ARITH;
        } else if (opc == 0xD7) {
            in->op = OP_XLAT;
            in->memop = true;
        } else if (opc >= 0xD8 && opc <= 0xDF) {
            uint8_t m = *p;
            bool known = x87_known(opc & 7, m);
            MODRM();
            if (!known ||
                (p66 && m < 0xC0 && in->memop && (opc == 0xD9 || opc == 0xDD) &&
                 (m & 0x20) && !(m & 8))) {
                /* Also FNSTENV and others with 16-bit images */
                set_bad(in);
            } else {
                in->op = OP_X87;
                in->sub = opc & 7;
                in->opc = m;
                /* #NM and a fallback show the flags, and fcmov reads them */
                in->reads = F_ARITH;
                if ((in->sub == 3 || in->sub == 7) && m >= 0xE8 && m < 0xF8) {
                    /* fucomi, fcomi and their popping forms */
                    in->writes = F_ARITH;
                }
            }
        } else if (opc >= 0xE0 && opc <= 0xE3) {
            in->op = OP_JRCXZ;
            in->sub = opc == 0xE3   ? (in->addr32 ? 1 : 0)
                      : opc == 0xE2 ? 2
                      : opc == 0xE1 ? 3
                                    : 4;
            if (opc == 0xE1 || opc == 0xE0) {
                in->reads = F_Z;
            }
            IMM(1);
        } else if (opc == 0xE4 || opc == 0xE5 || opc == 0xE6 || opc == 0xE7) {
            w = (opc & 1) ? (sz == 8 ? 4 : sz) : 1;
            in->op = opc < 0xE6 ? OP_IN : OP_OUT;
            in->imm = *p++;
            in->has_imm = true;
        } else if (opc == 0xE8) {
            in->op = OP_CALL;
            in->memop = true;
            IMM(4);
        } else if (opc == 0xE9) {
            in->op = OP_JMP;
            IMM(4);
        } else if (opc == 0xEB) {
            in->op = OP_JMP;
            IMM(1);
        } else if (opc == 0xEC || opc == 0xED || opc == 0xEE || opc == 0xEF) {
            w = (opc & 1) ? (sz == 8 ? 4 : sz) : 1;
            in->op = opc < 0xEE ? OP_IN : OP_OUT;
        } else if (opc == 0xF4) {
            in->op = OP_HLT;
        } else if (opc == 0xF5) {
            in->op = OP_CMC;
            in->reads = F_C;
            in->writes = F_C;
        } else if (opc == 0xF6 || opc == 0xF7) {
            w = opc == 0xF6 ? 1 : sz;
            MODRM();
            int s = in->reg & 7;
            in->reg = 0;
            MARK_HIGH();
            in->high_reg = false;
            switch (s) {
            case 0:
            case 1:
                in->op = OP_ALU;
                in->sub = ALU_TEST;
                in->writes = F_ARITH;
                IMM(IMMSZ(w));
                break;
            case 2:
                in->op = OP_NOT;
                break;
            case 3:
                in->op = OP_NEG;
                in->writes = F_ARITH;
                break;
            case 4:
            case 5:
                in->op = OP_MUL;
                in->sub = s - 4;
                in->writes = F_ARITH;
                break;
            default:
                in->op = OP_DIV;
                in->sub = s - 6;
                in->writes = F_ARITH;
                break;
            }
        } else if (opc == 0xF8) {
            in->op = OP_CLC;
            in->writes = F_C;
        } else if (opc == 0xF9) {
            in->op = OP_STC;
            in->writes = F_C;
        } else if (opc == 0xFA) {
            in->op = OP_CLI;
        } else if (opc == 0xFB) {
            in->op = OP_STI;
        } else if (opc == 0xFC) {
            in->op = OP_CLD;
        } else if (opc == 0xFD) {
            in->op = OP_STD;
        } else if (opc == 0xFE || opc == 0xFF) {
            w = opc == 0xFE ? 1 : sz;
            MODRM();
            int s = in->reg & 7;
            in->reg = 0;
            if (s == 0 || s == 1) {
                in->op = OP_INCDEC;
                in->sub = s;
                in->writes = F_V | F_Z | F_N | F_P | F_A;
                MARK_HIGH();
                in->high_reg = false;
            } else if (opc == 0xFF && s == 2) {
                w = tr_compat ? 4 : 8;
                in->op = OP_CALLI;
                in->memop = true;
            } else if (opc == 0xFF && s == 4) {
                w = tr_compat ? 4 : 8;
                in->op = OP_JMPI;
            } else if (opc == 0xFF && s == 6) {
                w = stack_w;
                in->op = OP_PUSH;
            } else if (opc == 0xFF && (s == 3 || s == 5)) {
                if (in->rm_reg || (!tr_user && s == 3)) {
                    set_bad(in);
                } else {
                    in->op = OP_FAR;
                    in->sub = s == 3 ? 1 : 2;
                    in->memop = true;
                    in->reads = F_ARITH;
                }
            } else {
                BADUD();
            }
        } else if (opc == 0x6C || opc == 0x6D || opc == 0x6E || opc == 0x6F) {
            set_bad(in);
        } else if ((opc == 0xCA || opc == 0xCB) && !tr_user) {
            set_bad(in);
        } else if (opc == 0xCA || opc == 0xCB) {
            in->op = OP_FAR;
            in->memop = true;
            in->reads = F_ARITH;
            if (opc == 0xCA) {
                in->imm = *(uint16_t *)p;
                p += 2;
            }
        } else if (opc == 0xC8) {
            in->op = OP_ENTER;
            in->memop = true;
            in->imm = *(uint16_t *)p;
            p += 2;
            in->sub = *p++ & 31;
            w = stack_w;
        } else if (tr_has_tzcnt && (opc == 0xC4 || opc == 0xC5)) {
            /*
             * VEX 2-byte (0xC5) and 3-byte (0xC4) prefix. In 32-bit code les
             * and lds took the memory forms above, so these are VEX too.
             */
            if (p66 || in->rep || in->lock || has_rex) {
                BADUD();
            } else {
                uint8_t vmap, vr, vx, vb, vw, vvvv, vl, vpp;
                if (opc == 0xC5) {
                    uint8_t v1 = *p++;
                    vr = (~v1 >> 7) & 1;
                    vx = 0;
                    vb = 0;
                    vmap = 1;
                    vw = 0;
                    vvvv = (~v1 >> 3) & 0xF;
                    vl = (v1 >> 2) & 1;
                    vpp = v1 & 3;
                } else {
                    uint8_t v1 = *p++, v2 = *p++;
                    vr = (~v1 >> 7) & 1;
                    vx = (~v1 >> 6) & 1;
                    vb = (~v1 >> 5) & 1;
                    vmap = v1 & 0x1F;
                    vw = (v2 >> 7) & 1;
                    vvvv = (~v2 >> 3) & 0xF;
                    vl = (v2 >> 2) & 1;
                    vpp = v2 & 3;
                }
                uint8_t mand = vpp == 1   ? 0x66
                               : vpp == 2 ? 0xF3
                               : vpp == 3 ? 0xF2
                                          : 0;
                rex = (vw << 3) | (vr << 2) | (vx << 1) | vb;
                w = vw ? 8 : 4;
                in->vvvv = vvvv;
                in->vex_map = vmap;
                in->vex_l = vl != 0;
                in->vex_w = vw != 0;
                in->pfx = mand;
                in->rep = 0;
                if (vmap < 1 || vmap > 3) {
                    BADUD();
                } else {
                    uint8_t vop = *p++;
                    in->opc = vop;
                    bool is_bmi = false;
                    /*
                     * 32-bit code reaches xmm0-7 and eight general
                     * registers. TCG keeps what the encodings beyond that
                     * do, and what W means for a general register there,
                     * gathers, whose element addresses would need wrapping
                     * at 4 GB, and BMI's 32-bit forms: none matters to
                     * speed.
                     */
                    bool compat_tcg =
                        tr_compat &&
                        (vb || vvvv >= 8 ||
                         (vmap == 2 &&
                          (vop >= 0xF0 || (vop >= 0x90 && vop <= 0x93))) ||
                         (vmap == 3 && vop == 0xF0) ||
                         (vw && ((vmap == 1 &&
                                  (vop == 0x6E || vop == 0x7E || vop == 0x2A ||
                                   vop == 0x2C || vop == 0x2D)) ||
                                 (vmap == 3 && (vop == 0x16 || vop == 0x22)))));
                    if (compat_tcg) {
                        set_bad(in);
                    } else if (vmap == 2) {
                        if (vop == 0xF2 && mand == 0) {
                            is_bmi = true;
                            if (vl) {
                                BADUD();
                            } else {
                                MODRM();
                                in->op = OP_BMI;
                                in->sub = BMI_ANDN;
                                in->writes = F_ARITH;
                            }
                        } else if (vop == 0xF3 && mand == 0) {
                            is_bmi = true;
                            if (vl) {
                                BADUD();
                            } else {
                                MODRM();
                                int s = in->reg & 7;
                                if (s == 1 || s == 2 || s == 3) {
                                    in->op = OP_BMI;
                                    in->sub = s == 1   ? BMI_BLSR
                                              : s == 2 ? BMI_BLSMSK
                                                       : BMI_BLSI;
                                    in->writes = F_ARITH;
                                } else {
                                    BADUD();
                                }
                            }
                        } else if (vop == 0xF5 && (mand == 0 || mand == 0xF2 ||
                                                   mand == 0xF3)) {
                            is_bmi = true;
                            if (vl) {
                                BADUD();
                            } else {
                                MODRM();
                                in->op = OP_BMI;
                                if (mand == 0) {
                                    in->sub = BMI_BZHI;
                                    in->writes = F_ARITH;
                                } else if (mand == 0xF2) {
                                    in->sub = BMI_PDEP;
                                } else {
                                    in->sub = BMI_PEXT;
                                }
                            }
                        } else if (vop == 0xF6 && mand == 0xF2) {
                            is_bmi = true;
                            if (vl) {
                                BADUD();
                            } else {
                                MODRM();
                                in->op = OP_BMI;
                                in->sub = BMI_MULX;
                            }
                        } else if (vop == 0xF7) {
                            is_bmi = true;
                            if (vl) {
                                BADUD();
                            } else {
                                MODRM();
                                in->op = OP_BMI;
                                if (mand == 0) {
                                    in->sub = BMI_BEXTR;
                                    in->writes = F_ARITH;
                                } else if (mand == 0x66) {
                                    in->sub = BMI_SHLX;
                                } else if (mand == 0xF3) {
                                    in->sub = BMI_SARX;
                                } else {
                                    in->sub = BMI_SHRX;
                                }
                            }
                        }
                    } else if (vmap == 3 && vop == 0xF0 && mand == 0xF2) {
                        is_bmi = true;
                        if (vl) {
                            BADUD();
                        } else {
                            MODRM();
                            in->op = OP_BMI;
                            in->sub = BMI_RORX;
                            in->has_imm = true;
                            in->imm = *p++;
                        }
                    }
                    if (!is_bmi && !compat_tcg) {
                        if (!(tr_mode & MODE_AVX)) {
                            set_bad(in);
                        } else if (vmap == 1 && vop == 0xAE && mand == 0 &&
                                   !vl && !vvvv) {
                            MODRM();
                            int s = in->reg & 7;
                            if (!in->rm_reg && s == 2) {
                                in->op = OP_LDMXCSR;
                            } else if (!in->rm_reg && s == 3) {
                                in->op = OP_STMXCSR;
                            } else {
                                set_bad(in);
                            }
                        } else if (!(vex_forms[vmap - 1][vop] &
                                     prefix_bit(mand))) {
                            set_bad(in);
                        } else if (vmap == 2 && vop >= 0x90 && vop <= 0x93) {
                            /*
                             * AVX2 VSIB gather: VPGATHERDD/DQ/QD/QQ
                             * (90/91), VGATHERDPS/DPD/QPS/QPD (92/93).
                             * VSIB allows index==4 (XMM4/YMM4), so
                             * decode ModRM+VSIB directly instead of
                             * MODRM().
                             */
                            uint8_t m_ = *p++;
                            int mod_ = m_ >> 6, rm_ = m_ & 7;
                            in->reg = ((m_ >> 3) & 7) | ((rex & 4) << 1);
                            if (mod_ == 3 || rm_ != 4 || in->addr16) {
                                BADUD();
                            } else {
                                uint8_t s_ = *p++;
                                in->memop = true;
                                in->no_index = false;
                                in->index =
                                    ((s_ >> 3) & 7) | ((rex & 2) << 2);
                                in->scale = s_ >> 6;
                                int bs_ = s_ & 7;
                                if (bs_ == 5 && mod_ == 0) {
                                    in->no_base = true;
                                    in->disp = *(int32_t *)p;
                                    p += 4;
                                } else {
                                    in->base = bs_ | ((rex & 1) << 3);
                                }
                                if (mod_ == 1) {
                                    in->disp = *(int8_t *)p++;
                                } else if (mod_ == 2) {
                                    in->disp = *(int32_t *)p;
                                    p += 4;
                                }
                                if (in->reg == in->vvvv ||
                                    in->reg == in->index ||
                                    in->vvvv == in->index) {
                                    BADUD();
                                } else {
                                    in->op = OP_VEX;
                                }
                            }
                        } else {
                            in->op = OP_VEX;
                            if (vmap != 1 || vop != 0x77) {
                                MODRM();
                            }
                            if (vmap == 3 ||
                                (vmap == 1 &&
                                 ((vop >= 0x70 && vop <= 0x73) || vop == 0xC2 ||
                                  (vop >= 0xC4 && vop <= 0xC6)))) {
                                in->has_imm = true;
                                in->imm = *p++;
                            }
                            /* VUCOMISS, VTESTPS, VPTEST and VPCMPESTRI */
                            if ((vmap == 1 && (vop & ~1) == 0x2E) ||
                                (vmap == 2 && ((vop & ~1) == 0x0E ||
                                               vop == 0x17)) ||
                                (vmap == 3 && (vop & ~3) == 0x60)) {
                                in->writes = F_ARITH;
                            }
                        }
                    }
                }
            }
        } else if (opc == 0x06 || opc == 0x07 || opc == 0x0E || opc == 0x16 ||
                   opc == 0x17 || opc == 0x1E || opc == 0x1F || opc == 0x27 ||
                   opc == 0x2F || opc == 0x37 || opc == 0x3F || opc == 0x60 ||
                   opc == 0x61 || opc == 0x62 || opc == 0x82 || opc == 0x9A ||
                   opc == 0xC4 || opc == 0xC5 || opc == 0xCE || opc == 0xD4 ||
                   opc == 0xD5 || opc == 0xD6 || opc == 0xEA) {
            BADUD();
        } else {
            set_bad(in);
        }
    } else {
        /*
         * Two-byte map. SSE decodes by opcode and mandatory prefix in
         * emit_sse.c.
         */
        uint8_t mand = last_mand ? last_mand : p66 ? 0x66 : 0;
#define SSE_FORM()                                                             \
    do {                                                                       \
        MODRM();                                                               \
        in->op = OP_SSE;                                                       \
        in->opc = opc;                                                         \
        in->pfx = mand;                                                        \
        in->rep = 0;                                                           \
    } while (0)
        if (opc >= 0x10 && opc <= 0x17) {
            SSE_FORM();
        } else if (opc == 0x18) {
            MODRM();
            if (in->rm_reg) {
                in->op = OP_NOP;
            } else {
                in->op = OP_PREFETCH;
                in->memop = false;
            }
        } else if (opc >= 0x19 && opc <= 0x1F) {
            MODRM();
            in->op = OP_NOP;
            in->memop = false;
        } else if (opc >= 0x28 && opc <= 0x2F) {
            SSE_FORM();
            if (opc >= 0x2E) {
                in->writes = F_ARITH; /* ucomis, comis */
            }
        } else if (opc == 0x77) {
            in->op = OP_SSE;
            in->opc = opc;
            in->pfx = mand;
            in->rep = 0;
        } else if (opc >= 0x50 && opc <= 0x7F) {
            SSE_FORM();
            if ((opc >= 0x71 && opc <= 0x73) || opc == 0x70) {
                in->has_imm = true;
                in->imm = *p++;
            }
        } else if (opc == 0xC2 || opc == 0xC4 || opc == 0xC5 || opc == 0xC6) {
            SSE_FORM();
            in->has_imm = true;
            in->imm = *p++;
        } else if (opc >= 0xD0 && opc <= 0xFE) {
            SSE_FORM();
        } else if (opc == 0x34 || opc == 0x35) {
            in->op = opc == 0x34 ? OP_SYSENTER : OP_SYSEXIT;
            in->writes = F_ARITH;
            in->reads = F_ARITH;
        } else if (opc == 0xA0 || opc == 0xA8) {
            in->op = OP_PUSH;
            in->sub = (opc == 0xA0 ? 4 : 5) + 1;
            w = stack_w;
        } else if (opc == 0xA1 || opc == 0xA9) {
            in->op = OP_MOV_SEG;
            in->pop_seg = true;
            in->sub = opc == 0xA1 ? 4 : 5;
            w = stack_w;
        } else if (opc == 0x02 || opc == 0x03) {
            MODRM();
            in->op = OP_LTR;
            in->sub = opc == 0x02 ? 6 : 7;
            in->writes = F_Z;
        } else if (opc == 0x05) {
            in->op = OP_SYSCALL;
            in->writes = F_ARITH;
            in->reads = F_ARITH;
        } else if (opc == 0x07) {
            in->op = OP_SYSRET;
            in->writes = F_ARITH;
        } else if (opc == 0x0B) {
            BADUD();
        } else if (opc == 0x0D) {
            MODRM();
            in->op = in->rm_reg ? OP_UD : OP_PREFETCH;
            in->memop = false;
        } else if (opc == 0x00) {
            MODRM();
            int s = in->reg & 7;
            if (s == 0 || s == 1 || s == 2 || s == 3) {
                in->op = OP_LTR;
                in->sub = s == 0 ? 3 : s == 1 ? 1 : s == 2 ? 2 : 0;
                w = in->rm_reg && (s < 2) ? sz : 2;
            } else if (s == 4 || s == 5) {
                in->op = OP_LTR;
                in->sub = s;
                in->writes = F_Z;
                w = 2;
            } else {
                BADUD();
            }
        } else if (opc == 0x01) {
            uint8_t m = *p;
            if (m == 0xF8) {
                p++;
                in->op = OP_SWAPGS;
            } else if (m == 0xF9) {
                p++;
                in->op = OP_RDTSCP;
            } else if (m == 0xD0) {
                in->op = OP_XGETBV;
                p++;
            } else if (m == 0xD1) {
                in->op = OP_XSETBV;
                p++;
            } else {
                MODRM();
                int s = in->reg & 7;
                if (in->rm_reg) {
                    set_bad(in);
                } else if (s <= 3) {
                    in->op = OP_LGDT;
                    in->sub = s == 2 ? 0 : s == 3 ? 1 : s == 0 ? 2 : 3;
                } else if (s == 7) {
                    in->op = OP_INVLPG;
                    in->memop = false;
                } else {
                    set_bad(in);
                }
            }
        } else if (opc == 0x06) {
            in->op = OP_CLTS;
        } else if (opc == 0x08 || opc == 0x09) {
            in->op = OP_WBINVD;
        } else if (opc == 0x20 || opc == 0x22) {
            uint8_t m = *p++;
            in->op = OP_MOV_CR;
            in->to_reg = opc == 0x20;
            in->rm_reg = true;
            in->rm = (m & 7) | ((rex & 1) << 3);
            in->reg = ((m >> 3) & 7) | ((rex & 4) << 1);
        } else if (opc == 0x21 || opc == 0x23) {
            uint8_t m = *p++;
            in->op = OP_MOV_DR;
            in->to_reg = opc == 0x21;
            in->rm = (m & 7) | ((rex & 1) << 3);
            in->reg = ((m >> 3) & 7);
        } else if (opc == 0x30) {
            in->op = OP_WRMSR;
        } else if (opc == 0x31) {
            in->op = OP_RDTSC;
        } else if (opc == 0x32) {
            in->op = OP_RDMSR;
        } else if (opc == 0x38 || opc == 0x3A) {
            if (opc == 0x38 && (p[0] == 0xF0 || p[0] == 0xF1) &&
                last_mand == 0xF2) {
                bool byte = p[0] == 0xF0;
                p++;
                MODRM();
                in->op = OP_CRC32;
                in->srcsz = byte ? 1 : 0;
                if (byte && !has_rex && in->rm_reg && in->rm >= 4 &&
                    in->rm <= 7) {
                    in->high_rm = true;
                }
                /* movbe */
            } else if (opc == 0x38 && p[0] == 0xF0 && mand != 0xF2 &&
                       mand != 0xF3) {
                p++;
                MODRM();
                in->op = in->rm_reg ? OP_UD : OP_MOVBE;
                in->to_reg = true;
            } else if (opc == 0x38 && p[0] == 0xF1 && mand != 0xF2 &&
                       mand != 0xF3) {
                p++;
                MODRM();
                in->op = in->rm_reg ? OP_UD : OP_MOVBE;
                in->to_reg = false;
            } else if (opc == 0x38 && p[0] == 0x82 && mand == 0x66) {
                p++;
                MODRM();
                in->op = in->rm_reg ? OP_UD : OP_INVPCID;
            } else if (mand == 0x66 &&
                       ((opc == 0x38 &&
                         (p[0] <= 0x0B || (p[0] >= 0x1C && p[0] <= 0x1E))) ||
                        (opc == 0x3A && p[0] == 0x0F))) {
                /* SSSE3 */
                bool imm = opc == 0x3A;
                opc = *p++;
                SSE_FORM();
                in->sub = imm ? 2 : 1;
                if (imm) {
                    in->has_imm = true;
                    in->imm = *p++;
                }
            } else if (mand == 0x66 && opc == 0x38 &&
                       (p[0] == 0x10 || p[0] == 0x14 || p[0] == 0x15 ||
                        p[0] == 0x17 || (p[0] >= 0x20 && p[0] <= 0x25) ||
                        (p[0] >= 0x28 && p[0] <= 0x2B) ||
                        (p[0] >= 0x30 && p[0] <= 0x35) ||
                        (p[0] >= 0x37 && p[0] <= 0x41) ||
                        (p[0] >= 0xDB && p[0] <= 0xDF))) {
                opc = *p++;
                SSE_FORM();
                in->sub = 3;
                if (opc == 0x17) {
                    in->writes = F_ARITH; /* ptest */
                } else if (opc == 0x2A && in->rm_reg) {
                    set_bad(in); /* movntdqa */
                }
            } else if (mand == 0x66 && opc == 0x3A &&
                       ((p[0] >= 0x08 && p[0] <= 0x0E) ||
                        (p[0] >= 0x14 && p[0] <= 0x17) ||
                        (p[0] >= 0x20 && p[0] <= 0x22) ||
                        (p[0] >= 0x40 && p[0] <= 0x42) || p[0] == 0x44 ||
                        p[0] == 0xDF)) {
                opc = *p++;
                SSE_FORM();
                in->sub = 4;
                in->has_imm = true;
                in->imm = *p++;
                /* pcmpestrm/i, pcmpistrm/i */
            } else if (mand == 0x66 && opc == 0x3A &&
                       (p[0] >= 0x60 && p[0] <= 0x63)) {
                opc = *p++;
                SSE_FORM();
                in->sub = 5;
                in->has_imm = true;
                in->imm = *p++;
                in->writes = F_ARITH;
            } else {
                BADUD();
            }
        } else if (opc >= 0x40 && opc <= 0x4F) {
            MODRM();
            in->op = OP_CMOV;
            in->cc = opc & 15;
            in->reads = cc_reads[in->cc];
        } else if (opc >= 0x80 && opc <= 0x8F) {
            in->op = OP_JCC;
            in->cc = opc & 15;
            in->reads = cc_reads[in->cc];
            IMM(4);
        } else if (opc >= 0x90 && opc <= 0x9F) {
            w = 1;
            MODRM();
            in->op = OP_SETCC;
            in->cc = opc & 15;
            in->reads = cc_reads[in->cc];
            MARK_HIGH();
            in->high_reg = false;
        } else if (opc == 0xA2) {
            in->op = OP_CPUID;
        } else if (opc == 0xA3 || opc == 0xAB || opc == 0xB3 || opc == 0xBB) {
            MODRM();
            in->op = OP_BT;
            in->sub = opc == 0xA3 ? 0 : opc == 0xAB ? 1 : opc == 0xB3 ? 2 : 3;
            in->writes = F_ARITH & ~F_Z;
        } else if (opc == 0xBA) {
            MODRM();
            int s = in->reg & 7;
            if (s < 4) {
                BADUD();
            } else {
                in->op = OP_BT;
                in->sub = s - 4;
                in->writes = F_ARITH & ~F_Z;
                in->has_imm = true;
                in->imm = *p++;
            }
        } else if (opc == 0xA4 || opc == 0xA5 || opc == 0xAC || opc == 0xAD) {
            MODRM();
            in->op = OP_SHD;
            in->sub = opc >= 0xAC;
            if (opc & 1) {
                in->by_cl = true;
                in->reads = F_ARITH;
            } else {
                in->has_imm = true;
                in->imm = *p++;
                in->imm &= sz == 8 ? 63 : 31;
                if (in->imm) {
                    in->writes = F_ARITH;
                }
            }
        } else if (opc == 0xAE) {
            uint8_t m = *p;
            int s = (m >> 3) & 7;
            if ((m >> 6) == 3 && !mand) {
                p++;
                if (s == 5 || s == 6 || s == 7) {
                    in->op = OP_FENCE;
                    in->sub = s == 6 ? 0 : s == 7 ? 1 : 2;
                } else {
                    set_bad(in);
                }
            } else if ((m >> 6) == 3 && mand == 0xF3 && s <= 3 && !tr_compat &&
                       tr_has_tzcnt) {
                MODRM();
                in->op = OP_FSGSBASE;
                in->sub = s;
                in->rep = 0;
                w = (rex & 8) ? 8 : 4;
            } else if ((m >> 6) != 3 && !mand) {
                MODRM();
                in->reg = s;
                if (s == 0) {
                    in->op = OP_FXSAVE;
                } else if (s == 1) {
                    in->op = OP_FXRSTOR;
                } else if (s == 2) {
                    in->op = OP_LDMXCSR;
                } else if (s == 3) {
                    in->op = OP_STMXCSR;
                } else if ((s == 4 || s == 6) && !tr_compat && tr_has_tzcnt) {
                    in->op = OP_XSAVE;
                } else if (s == 5 && !tr_compat && tr_has_tzcnt) {
                    in->op = OP_XRSTOR;
                } else if (s == 7) {
                    in->op = OP_CLFLUSH;
                    in->memop = false;
                } else {
                    set_bad(in);
                }
            } else {
                set_bad(in);
            }
        } else if (opc == 0xAF) {
            MODRM();
            in->op = OP_IMUL;
            in->writes = F_ARITH;
        } else if (opc == 0xB0 || opc == 0xB1) {
            w = opc == 0xB0 ? 1 : sz;
            MODRM();
            in->op = OP_CMPXCHG;
            in->writes = F_ARITH;
            MARK_HIGH();
        } else if (opc == 0xB6 || opc == 0xB7 || opc == 0xBE || opc == 0xBF) {
            MODRM();
            in->op = opc < 0xBE ? OP_MOVZX : OP_MOVSX;
            in->srcsz = (opc & 1) ? 2 : 1;
            if (in->srcsz == 1 && !has_rex && in->rm_reg && in->rm >= 4 &&
                in->rm <= 7) {
                in->high_rm = true;
            }
        } else if (opc == 0xB8 && mand == 0xF3) {
            MODRM();
            in->op = OP_POPCNT;
            in->rep = 0;
            in->writes = F_ARITH;
        } else if (opc == 0xBC || opc == 0xBD) {
            MODRM();
            if (mand == 0xF3) {
                in->op = opc == 0xBC ? OP_TZCNT : OP_LZCNT;
                in->rep = 0;
            } else {
                in->op = opc == 0xBC ? OP_BSF : OP_BSR;
            }
            in->writes = F_ARITH;
            /*
             * A zero source leaves the destination. Flags other than ZF are
             * undefined.
             */
        } else if (opc == 0xC0 || opc == 0xC1) {
            w = opc == 0xC0 ? 1 : sz;
            MODRM();
            in->op = OP_XADD;
            in->writes = F_ARITH;
            MARK_HIGH();
        } else if (opc == 0xC3) {
            MODRM();
            in->op = in->rm_reg || mand ? OP_UD : OP_MOV;
            in->to_reg = false;
        } else if (opc == 0xC7) {
            MODRM();
            if ((in->reg & 7) == 1 && !in->rm_reg) {
                in->op = OP_CMPXCHG8B;
                in->writes = F_Z;
            } else if ((in->reg & 7) == 6 && in->rm_reg &&
                       (!mand || mand == 0x66) && !tr_compat && tr_has_tzcnt) {
                in->op = OP_RDRAND;
                in->writes = F_ARITH;
            } else if ((in->reg & 7) == 7 && in->rm_reg && mand == 0xF3) {
                in->op = OP_RDPID;
            } else {
                set_bad(in);
            }
        } else if (opc >= 0xC8 && opc <= 0xCF) {
            in->op = OP_BSWAP;
            in->rm_reg = true;
            in->rm = (opc & 7) | ((rex & 1) << 3);
        } else if (opc == 0xFF) {
            BADUD();
        } else {
            set_bad(in);
        }
    }
    if ((in->op == OP_SSE && !in->sub &&
         !form_matches(in, sse_forms[in->opc])) ||
        (in->op == OP_VEX &&
         !form_matches(in, vex_forms[in->vex_map - 1][in->opc]))) {
        set_bad(in);
    }
    if (tr_compat && p66 &&
        (in->op == OP_JCC || in->op == OP_JMP || in->op == OP_CALL ||
         in->op == OP_JRCXZ || in->op == OP_JMPI || in->op == OP_CALLI ||
         in->op == OP_RET)) {
        /* the target wraps at 64 KB, and call and ret move two bytes */
        set_bad(in);
    }
    in->sz = w;
    in->next = rip + (p - b);
    if (in->op == OP_JCC || in->op == OP_JMP || in->op == OP_CALL ||
        in->op == OP_JRCXZ) {
        in->target =
            tr_compat ? (uint32_t)(in->next + in->imm) : in->next + in->imm;
    }
}

/* Everything else is #UD with a lock prefix. */
static bool lock_allowed(const Insn *in)
{
    if (in->rm_reg) {
        return false;
    }
    switch (in->op) {
    case OP_ALU:
        return !in->to_reg && in->sub < 7;
    case OP_BT:
        return in->sub != 0;
    case OP_INCDEC:
    case OP_NEG:
    case OP_NOT:
    case OP_XCHG:
    case OP_XADD:
    case OP_CMPXCHG:
    case OP_CMPXCHG8B:
        return true;
    default:
        return false;
    }
}

void x86_decode(uint64_t rip, Insn *in)
{
    /*
     * Decoding is from a buffer with zero padding, then checked: the
     * instruction must fit in what was fetched.
     */
    uint8_t b[32] = { 0 };
    memset(in, 0, sizeof *in);
    in->rip = rip;
    in->no_index = true;
    int got = tr_fetch(rip, b, 15);
    decode_inner(rip, in, b);
    int len = (int)(in->next - rip);
    if (len > 15 || in->next == 0) {
        memset(in, 0, sizeof *in);
        in->rip = rip;
        in->next = rip + 1;
        in->op = OP_UD;
    } else if (len > got) {
        /* The rest of the instruction lies on an unmapped page. */
        uint64_t fault_va = rip + got;
        memset(in, 0, sizeof *in);
        in->rip = rip;
        in->next = fault_va;
        set_bad(in);
        in->fetch_fault = true;
    }
    if (in->lock && in->op != OP_BAD && !lock_allowed(in)) {
        in->op = OP_UD;
    }
    if (in->op == OP_UD || in->op == OP_BAD) {
        in->writes = 0;
    }
}

/*
 * Whether nothing of the block can follow: the instruction goes somewhere
 * else, or the monitor goes on with a new block.
 */
bool insn_is_terminator(const Insn *in)
{
    switch (in->op) {
    case OP_JMP:
    case OP_JMPI:
    case OP_CALL:
    case OP_CALLI:
    case OP_RET:
    case OP_BAD:
    case OP_UD:
    case OP_SYSCALL:
    case OP_SYSRET:
    case OP_SYSENTER:
    case OP_SYSEXIT:
    case OP_IRET:
    case OP_FAR:
    case OP_INT:
    case OP_INT3:
    case OP_HLT:
    case OP_INVLPG:
    case OP_INVPCID:
    case OP_XSETBV:
        return true;
    default:
        return false;
    }
}
