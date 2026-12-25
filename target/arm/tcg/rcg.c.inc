/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * RCG for AArch64: under TCTI, an instruction that rcg-gen.py has a gadget
 * for becomes one rich op in place of its TCG ops. docs/devel/tcg-rcg.rst has
 * the whole picture.
 *
 * The functions here are called by trans_*() after decoding and every check.
 * They return whether they emitted a gadget; if not, they emitted nothing and
 * TCG's ops do the instruction, in the same TB.
 */

#ifdef TCG_HAVE_RCG

#include "host/cpuinfo.h"
#include "tcg/rcg-insn.h"

/*
 * What rcg-gen.py says of a gadget for an Advanced SIMD or floating-point
 * instruction: it depends on FPCR, needs the host's crypto extensions, shifts
 * to the right, or reads or writes the flags.
 */
enum {
    RCG_SIMD_FP = 1,
    RCG_SIMD_CRYPTO = 2,
    RCG_SIMD_RIGHT = 4,
    RCG_SIMD_FLAGS_IN = 8,
    RCG_SIMD_FLAGS_OUT = 16,
};

/*
 * An encoding that has a gadget: the bits of it that are not operands, which
 * mask of rcg_simd_masks[] those are, the above, and the gadget's index, which
 * is never 0.
 */
typedef struct RCGSimd {
    uint32_t key;
    uint8_t mask;
    uint8_t flags;
    uint16_t gadget;
} RCGSimd;

#include "tcg/rcg-table.c.inc"

static bool rcg_ok(DisasContext *s)
{
    return rcg_usable(s->base.plugin_enabled);
}

static void rcg_emit(DisasContext *s, const RCGGadget *g, const RCGInsn *r)
{
    rcg_gen(g, r, s->pc_curr);
}

/* The gadget reads, or writes, general register @reg, where 31 is SP. */
static void rcg_src_sp(RCGInsn *r, unsigned word, int reg)
{
    rcg_word_in(r, word, tcgv_i64_temp(cpu_X[reg]));
}

static void rcg_dst_sp(RCGInsn *r, unsigned word, int reg)
{
    rcg_word_out(r, word, tcgv_i64_temp(cpu_X[reg]));
}

/* The same, where 31 is ZR. */
static void rcg_src(RCGInsn *r, unsigned word, int reg)
{
    if (reg == 31) {
        rcg_word(r, word, RCG_ZERO_OFS);
    } else {
        rcg_src_sp(r, word, reg);
    }
}

static void rcg_dst(RCGInsn *r, unsigned word, int reg)
{
    if (reg == 31) {
        rcg_word(r, word, RCG_SINK_OFS);
    } else {
        rcg_dst_sp(r, word, reg);
    }
}

static void rcg_flags_in(RCGInsn *r)
{
    rcg_in(r, tcgv_i32_temp(cpu_CF));
    rcg_in(r, tcgv_i32_temp(cpu_VF));
    rcg_in(r, tcgv_i32_temp(cpu_NF));
    rcg_in(r, tcgv_i32_temp(cpu_ZF));
}

static void rcg_flags_out(RCGInsn *r)
{
    rcg_out(r, tcgv_i32_temp(cpu_CF));
    rcg_out(r, tcgv_i32_temp(cpu_VF));
    rcg_out(r, tcgv_i32_temp(cpu_NF));
    rcg_out(r, tcgv_i32_temp(cpu_ZF));
}

/* The gadget reads env's pc, and @word is what to add for pc_curr + @diff. */
static bool rcg_pc(DisasContext *s, RCGInsn *r, unsigned word, int64_t diff)
{
    if (!(tb_cflags(s->base.tb) & CF_PCREL)) {
        return false;
    }
    assert(s->pc_save != -1);
    rcg_word(r, word, s->pc_curr - s->pc_save + diff);
    rcg_in(r, tcgv_i64_temp(cpu_pc));
    return true;
}

/*
 * Integer instructions
 */

static bool rcg_alu(DisasContext *s, const RCGGadget *g, bool flags, bool rd_sp,
                    int rd, bool rn_sp, int rn, int rm, int64_t imm)
{
    RCGInsn r = { };

    if (!g || !rcg_ok(s)) {
        return false;
    }
    (rd_sp ? rcg_dst_sp : rcg_dst)(&r, RCG_W_D, rd);
    (rn_sp ? rcg_src_sp : rcg_src)(&r, RCG_W_N, rn);
    rcg_src(&r, RCG_W_M, rm);
    /* A second operand is an immediate, or a register and its shift. */
    rcg_word(&r, RCG_W_IMM, imm);
    rcg_word(&r, RCG_W_SH, imm);
    if (flags) {
        rcg_flags_out(&r);
    }
    rcg_emit(s, g, &r);
    return true;
}

/* ADDS, SUBS, ANDS or BICS, or what does the same without a result. */
static unsigned rcg_setter(unsigned op, int rd)
{
    if (rd == 31) {
        switch (op) {
        case RCG_ALU_ADDS:
            return RCG_ALU_CMN;
        case RCG_ALU_SUBS:
            return RCG_ALU_CMP;
        case RCG_ALU_ANDS:
            return RCG_ALU_TST;
        }
    }
    return op;
}

static bool rcg_addsub_imm(DisasContext *s, arg_rri_sf *a, bool sub,
                           bool setflags)
{
    unsigned op = setflags ? (sub ? RCG_ALU_SUBS : RCG_ALU_ADDS) : RCG_ALU_ADD;

    op = rcg_setter(op, setflags ? a->rd : 0);
    return rcg_alu(s, rcg_alu_i[op][a->sf], setflags, !setflags, a->rd,
                   true, a->rn, 31, sub && !setflags ? -a->imm : a->imm);
}

static bool rcg_addsub_reg(DisasContext *s, arg_addsub_shift *a, bool sub,
                           bool setflags)
{
    unsigned op = setflags ? (sub ? RCG_ALU_SUBS : RCG_ALU_ADDS)
                           : (sub ? RCG_ALU_SUB : RCG_ALU_ADD);

    op = rcg_setter(op, setflags ? a->rd : 0);
    return rcg_alu(s, rcg_alu_r[op][a->sf][a->sa ? a->st + 1 : 0], setflags,
                   false, a->rd, false, a->rn, a->rm, a->sa);
}

static bool rcg_addsub_ext(DisasContext *s, arg_addsub_ext *a, bool sub,
                           bool setflags)
{
    unsigned op = setflags ? (sub ? RCG_ALU_SUBS : RCG_ALU_ADDS)
                           : (sub ? RCG_ALU_SUB : RCG_ALU_ADD);
    const RCGGadget *g;

    op = rcg_setter(op, setflags ? a->rd : 0);
    if ((a->st & 3) == MO_64 || (!a->sf && (a->st & 3) == MO_32)) {
        /* All that the operation takes of the register: LSL. */
        g = rcg_alu_r[op][a->sf][a->sa ? 1 : 0];
    } else {
        g = rcg_alu_x[op][a->sf][a->st];
    }
    return rcg_alu(s, g, setflags, !setflags, a->rd, true, a->rn, a->rm, a->sa);
}

static bool rcg_logic_imm(DisasContext *s, unsigned op, bool sf, int rd, int rn,
                          uint64_t imm)
{
    bool setflags = op == RCG_ALU_ANDS;
    RCGInsn r = { };

    if (!rcg_ok(s)) {
        return false;
    }
    op = rcg_setter(op, setflags ? rd : 0);
    if (setflags) {
        rcg_dst(&r, RCG_W_D, rd);
        rcg_flags_out(&r);
    } else {
        rcg_dst_sp(&r, RCG_W_D, rd);
    }
    rcg_src(&r, RCG_W_N, rn);
    rcg_word(&r, RCG_W_IMM64, imm);
    rcg_emit(s, rcg_alu_i[op][sf], &r);
    return true;
}

static bool rcg_logic_reg(DisasContext *s, arg_logic_shift *a, unsigned op,
                          unsigned inv_op)
{
    bool setflags = op == RCG_ALU_ANDS;

    if (op == RCG_ALU_ORR && a->rn == 31 && !a->n) {
        /* MOV, and shifts by an immediate as compilers do not write them. */
        const RCGGadget *g = a->sa ? rcg_shift_i[a->st][a->sf]
                                   : rcg_mov[a->sf];

        return rcg_alu(s, g, false, false, a->rd, false, a->rm, 31, a->sa);
    }
    op = a->n ? inv_op : rcg_setter(op, setflags ? a->rd : 0);
    return rcg_alu(s, rcg_alu_r[op][a->sf][a->sa ? a->st + 1 : 0], setflags,
                   false, a->rd, false, a->rn, a->rm, a->sa);
}

/* A gadget of registers alone: @ra is -1 if there is none. */
static bool rcg_regs(DisasContext *s, const RCGGadget *g, int rd, int rn,
                     int rm, int ra)
{
    RCGInsn r = { };

    if (!rcg_ok(s)) {
        return false;
    }
    rcg_dst(&r, RCG_W_D, rd);
    rcg_src(&r, RCG_W_N, rn);
    rcg_src(&r, RCG_W_M, rm);
    if (ra >= 0) {
        rcg_src(&r, RCG_W_A, ra);
    }
    rcg_emit(s, g, &r);
    return true;
}

static bool rcg_do_rrr(DisasContext *s, arg_rrr_sf *a, unsigned op)
{
    return rcg_regs(s, rcg_rrr[op][a->sf], a->rd, a->rn, a->rm, -1);
}

static bool rcg_do_rr(DisasContext *s, const RCGGadget *g, int rd, int rn)
{
    return rcg_regs(s, g, rd, rn, 31, -1);
}

static bool rcg_mulh(DisasContext *s, arg_rrr *a, bool is_signed)
{
    return rcg_regs(s, &rcg_gadgets[is_signed ? RCG_G_SMULH : RCG_G_UMULH],
                    a->rd, a->rn, a->rm, -1);
}

static bool rcg_muladd(DisasContext *s, arg_rrrr *a, bool sf, bool is_sub,
                       MemOp mop)
{
    bool is_mul = a->ra == 31 && !is_sub;
    const RCGGadget *g;

    if (mop == MO_64) {
        g = is_mul ? rcg_rrr[RCG_RRR_MUL][sf] :
            (is_sub ? rcg_msub : rcg_madd)[sf];
    } else {
        bool u = !(mop & MO_SIGN);

        g = is_mul ? rcg_mull[u] : rcg_maddl[is_sub * 2 + u];
    }
    return rcg_regs(s, g, a->rd, a->rn, a->rm, is_mul ? -1 : a->ra);
}

static bool rcg_adc_sbc(DisasContext *s, arg_rrr_sf *a, bool is_sub,
                        bool setflags)
{
    RCGInsn r = { };

    if (!rcg_ok(s)) {
        return false;
    }
    rcg_dst(&r, RCG_W_D, a->rd);
    rcg_src(&r, RCG_W_N, a->rn);
    rcg_src(&r, RCG_W_M, a->rm);
    rcg_in(&r, tcgv_i32_temp(cpu_CF));
    if (setflags) {
        rcg_flags_out(&r);
    }
    rcg_emit(s, rcg_adc[setflags * 2 + is_sub][a->sf], &r);
    return true;
}

static bool rcg_movi(DisasContext *s, int rd, uint64_t imm)
{
    RCGInsn r = { };

    if (!rcg_ok(s)) {
        return false;
    }
    rcg_dst(&r, RCG_W_D, rd);
    rcg_word(&r, RCG_W_IMM64, imm);
    rcg_emit(s, &rcg_gadgets[RCG_G_MOVI], &r);
    return true;
}

static bool rcg_do_movk(DisasContext *s, arg_movw *a)
{
    uint64_t field = 0xffffull << (a->hw * 16);
    RCGInsn r = { };

    if (!rcg_ok(s)) {
        return false;
    }
    rcg_dst(&r, RCG_W_D, a->rd);
    rcg_src(&r, RCG_W_N, a->rd);
    rcg_word(&r, RCG_W_MASK, (a->sf ? UINT64_MAX : UINT32_MAX) & ~field);
    rcg_word(&r, RCG_W_IMM64, (uint64_t)a->imm << (a->hw * 16));
    rcg_emit(s, &rcg_gadgets[RCG_G_MOVK], &r);
    return true;
}

static bool rcg_do_adr(DisasContext *s, int rd, int64_t diff)
{
    RCGInsn r = { };

    if (!rcg_ok(s) || !rcg_pc(s, &r, RCG_W_IMM64, diff)) {
        return false;
    }
    rcg_dst(&r, RCG_W_D, rd);
    rcg_emit(s, &rcg_gadgets[RCG_G_ADR], &r);
    return true;
}

typedef enum {
    RCG_SBFM,
    RCG_BFM,
    RCG_UBFM,
} RCGBitfield;

static bool rcg_bitfield(DisasContext *s, RCGBitfield op, bool sf, int rd,
                         int rn, unsigned immr, unsigned imms)
{
    unsigned bits = sf ? 64 : 32;
    const RCGGadget *g;
    uint64_t mask;
    RCGInsn r = { };

    if (!rcg_ok(s)) {
        return false;
    }
    rcg_dst(&r, RCG_W_D, rd);
    rcg_src(&r, RCG_W_N, rn);
    rcg_word(&r, RCG_W_SH, immr);
    if (op == RCG_BFM && rd != 31) {
        rcg_in(&r, tcgv_i64_temp(cpu_X[rd]));
    }
    /* The field in the result of the rotation right by immr. */
    mask = imms >= immr ? MAKE_64BIT_MASK(0, imms - immr + 1)
                        : MAKE_64BIT_MASK(bits - immr, imms + 1);
    rcg_word(&r, RCG_W_MASK, mask);

    if (op == RCG_BFM) {
        g = rcg_bfm[sf];
    } else if (imms == bits - 1) {
        /* LSR and ASR. */
        g = rcg_shift_i[op == RCG_UBFM ? 1 : 2][sf];
    } else if (op == RCG_UBFM) {
        g = rcg_ubfm[sf];
        if (imms + 1 == immr) {
            g = rcg_shift_i[0][sf];
            rcg_word(&r, RCG_W_SH, bits - immr);
        } else if (immr == 0) {
            g = rcg_alu_i[RCG_ALU_AND][sf];
            rcg_word(&r, RCG_W_IMM64, mask);
        }
    } else if (sf && immr == 0 && (imms == 7 || imms == 15 || imms == 31)) {
        g = rcg_sxt[imms == 7 ? 0 : imms == 15 ? 1 : 2];
    } else {
        unsigned up = bits - 1 - imms;

        /* Down by less than up puts the field above bit 0. */
        g = rcg_sbfm[sf];
        rcg_word(&r, RCG_W_SH, up);
        rcg_word(&r, RCG_W_IMM, imms >= immr ? up + immr
                                             : up - (bits - immr));
    }
    rcg_emit(s, g, &r);
    return true;
}

static bool rcg_do_extr(DisasContext *s, arg_extract *a)
{
    RCGInsn r = { };

    if (!rcg_ok(s)) {
        return false;
    }
    rcg_dst(&r, RCG_W_D, a->rd);
    rcg_word(&r, RCG_W_SH, a->imm);
    if (a->rn == a->rm || a->imm == 0) {
        rcg_src(&r, RCG_W_N, a->rm);
        rcg_emit(s, rcg_shift_i[3][a->sf], &r);
        return true;
    }
    rcg_src(&r, RCG_W_N, a->rn);
    rcg_src(&r, RCG_W_M, a->rm);
    rcg_word(&r, RCG_W_IMM, (a->sf ? 64 : 32) - a->imm);
    rcg_emit(s, rcg_extr[a->sf], &r);
    return true;
}

static bool rcg_do_csel(DisasContext *s, arg_CSEL *a)
{
    RCGInsn r = { };
    const RCGGadget *g;

    if (a->cond >= 14 || !rcg_ok(s)) {
        return false;
    }
    rcg_dst(&r, RCG_W_D, a->rd);
    if (a->rn == 31 && a->rm == 31 && a->else_inc != a->else_inv &&
        (a->sf || a->else_inc)) {
        g = rcg_cset[a->else_inv][a->cond];
    } else {
        g = rcg_csel[a->else_inv * 2 + a->else_inc][a->sf][a->cond];
        rcg_src(&r, RCG_W_N, a->rn);
        rcg_src(&r, RCG_W_M, a->rm);
    }
    rcg_flags_in(&r);
    rcg_emit(s, g, &r);
    return true;
}

static bool rcg_do_ccmp(DisasContext *s, arg_CCMP *a)
{
    RCGInsn r = { };

    if (a->cond >= 14 || !rcg_ok(s)) {
        return false;
    }
    rcg_src(&r, RCG_W_N, a->rn);
    if (a->imm) {
        rcg_word(&r, RCG_W_IMM, a->y);
    } else {
        rcg_src(&r, RCG_W_M, a->y);
    }
    rcg_word(&r, RCG_W_NZCV, (int32_t)((uint32_t)a->nzcv << 28));
    rcg_flags_in(&r);
    rcg_flags_out(&r);
    rcg_emit(s, rcg_ccmp[a->op][a->imm][a->sf][a->cond], &r);
    return true;
}

/*
 * Branches
 */

static bool rcg_branch(DisasContext *s, const RCGGadget *g, int rn,
                       uint64_t mask, TCGLabel *label)
{
    RCGInsn r = { };

    if (!rcg_ok(s)) {
        return false;
    }
    rcg_src(&r, RCG_W_N, rn);
    rcg_word(&r, RCG_W_MASK, mask);
    rcg_gen_br(g, &r, label, RCG_JUMPS_START, s->pc_curr);
    return true;
}

static bool rcg_b_cond(DisasContext *s, int cond, TCGLabel *label)
{
    RCGInsn r = { };
    TCGOp *prev;

    if (!rcg_ok(s)) {
        return false;
    }
    prev = rcg_prev_op(s->base.insn_start);
    if (prev) {
        const void *setter = tcg_rich_gadget(prev);

        for (int i = 0; i < ARRAY_SIZE(rcg_fused_setter); i++) {
            if (rcg_fused_setter[i]->gadget == setter) {
                rcg_gen_br_join(prev, rcg_fused[i][cond], &r, label,
                                RCG_JUMPS_START, s->pc_curr);
                return true;
            }
        }
    }
    rcg_flags_in(&r);
    rcg_gen_br(rcg_bcond[cond], &r, label, RCG_JUMPS_START, s->pc_curr);
    return true;
}

/* BR, BLR and RET, as gen_a64_set_pc(). */
static bool rcg_indirect(DisasContext *s, int rn, bool link)
{
    int tbi = s->tbii && !regime_has_2_ranges(s->mmu_idx) ? 4 : s->tbii;
    RCGInsn r = { };

    if (!rcg_ok(s)) {
        return false;
    }
    if (link) {
        if (!rcg_pc(s, &r, RCG_W_IMM, 4)) {
            return false;
        }
        rcg_dst(&r, RCG_W_D, 30);
    }
    rcg_src(&r, RCG_W_N, rn);
    rcg_out(&r, tcgv_i64_temp(cpu_pc));
    rcg_emit(s, rcg_br[link][tbi], &r);
    s->pc_save = -1;
    return true;
}

/*
 * Loads and stores
 */

/*
 * Whether a gadget can make this access, which none can that checks MTE's
 * tags. *@align is set to whether it has to be one of those that check the
 * alignment; there are few, so @align is NULL where there are none.
 */
static bool rcg_mem_ok(DisasContext *s, MemOp memop, bool *align)
{
    bool need_align;

    if (!rcg_ok(s) || s->be_data != MO_LE ||
        s->mte_active[0] || s->mte_active[1] ||
        !tcg_rich_access(memop, &need_align) || (need_align && !align)) {
        return false;
    }
    if (align) {
        *align = need_align;
    }
    return true;
}

static unsigned rcg_mode_imm(bool w, bool p)
{
    return !w ? RCG_MODE_I : p ? RCG_MODE_POST : RCG_MODE_PRE;
}

static void rcg_base(RCGInsn *r, int rn, bool w)
{
    rcg_src_sp(r, RCG_W_N, rn);
    if (w) {
        rcg_dst_sp(r, RCG_W_N, rn);
    }
}

/* Which of the loads to a general register has this MemOp. */
static unsigned rcg_load_index(MemOp memop, bool ext)
{
    unsigned size = memop & MO_SIZE;

    return !(memop & MO_SIGN) ? size : 4 + size + (ext ? 3 : 0);
}

/* The register that is loaded or stored. */
static void rcg_data(RCGInsn *r, unsigned word, int rt, bool store)
{
    (store ? rcg_src : rcg_dst)(r, word, rt);
}

/* The same if it is a V register: these have no globals. */
static void rcg_data_v(DisasContext *s, RCGInsn *r, unsigned word, int rt)
{
    rcg_word(r, word, vec_full_reg_offset(s, rt));
}

/* After a gadget that wrote the low 128 bits of @rd, clears the rest. */
static void rcg_clear_high(DisasContext *s, int rd)
{
    unsigned vsz = vec_full_reg_size(s);

    if (vsz > 16) {
        tcg_gen_gvec_dup_imm(MO_64, vec_full_reg_offset(s, rd) + 16, vsz - 16,
                             vsz - 16, 0);
    }
}

static bool rcg_ldst_imm(DisasContext *s, arg_ldst_imm *a, MemOp memop,
                         int memidx, bool store)
{
    unsigned mode = rcg_mode_imm(a->w, a->p);
    RCGInsn r = { };

    if (!rcg_mem_ok(s, memop, NULL)) {
        return false;
    }
    rcg_data(&r, RCG_W_D, a->rt, store);
    rcg_base(&r, a->rn, a->w);
    rcg_word(&r, RCG_W_IMM, a->imm);
    rcg_word_mem(&r, memop, memidx);
    rcg_emit(s, store ? rcg_store[memop & MO_SIZE][mode] :
             rcg_load[rcg_load_index(memop, a->ext)][mode], &r);
    return true;
}

static bool rcg_ldst_imm_v(DisasContext *s, int rt, int rn, bool w, bool p,
                           int64_t imm, MemOp memop, bool store)
{
    RCGInsn r = { };

    if (!rcg_mem_ok(s, memop, NULL)) {
        return false;
    }
    rcg_data_v(s, &r, RCG_W_D, rt);
    rcg_base(&r, rn, w);
    rcg_word(&r, RCG_W_IMM, imm);
    rcg_word_mem(&r, memop, get_mem_index(s));
    rcg_emit(s, (store ? rcg_store_v : rcg_load_v)
             [memop & MO_SIZE][rcg_mode_imm(w, p)], &r);
    if (!store) {
        rcg_clear_high(s, rt);
    }
    return true;
}

/* The mode of an index extended by @opt, and shifted by the size if @shift. */
static unsigned rcg_mode_reg(int opt, bool shift)
{
    return (opt == 2 ? RCG_MODE_UW : opt == 6 ? RCG_MODE_SW : RCG_MODE_X) +
           shift;
}

QEMU_BUILD_BUG_ON(RCG_MODE_XS != RCG_MODE_X + 1 ||
                  RCG_MODE_UWS != RCG_MODE_UW + 1 ||
                  RCG_MODE_SWS != RCG_MODE_SW + 1);

static bool rcg_ldst_reg(DisasContext *s, arg_ldst *a, MemOp memop, bool store,
                         bool vector)
{
    unsigned size = memop & MO_SIZE;
    unsigned mode = rcg_mode_reg(a->opt, a->s && size);
    const RCGGadget *g;
    RCGInsn r = { };

    if (!rcg_mem_ok(s, memop, NULL)) {
        return false;
    }
    if (vector) {
        g = (store ? rcg_store_v : rcg_load_v)[size][mode];
        rcg_data_v(s, &r, RCG_W_D, a->rt);
    } else {
        g = store ? rcg_store[size][mode] :
            rcg_load[rcg_load_index(memop, a->ext)][mode];
        rcg_data(&r, RCG_W_D, a->rt, store);
    }
    rcg_src_sp(&r, RCG_W_N, a->rn);
    rcg_src(&r, RCG_W_M, a->rm);
    rcg_word_mem(&r, memop, get_mem_index(s));
    rcg_emit(s, g, &r);
    if (vector && !store) {
        rcg_clear_high(s, a->rt);
    }
    return true;
}

/* LDAR, STLR and their like, without the barriers. */
static bool rcg_ldst_ordered(DisasContext *s, int rt, int rn, int64_t imm,
                             MemOp memop, bool ext, bool store)
{
    unsigned size = memop & MO_SIZE;
    const RCGGadget *g;
    RCGInsn r = { };
    bool align;

    if (!rcg_mem_ok(s, memop, &align) || (align && (memop & MO_SIGN))) {
        return false;
    }
    if (align) {
        g = (store ? rcg_stlr : rcg_ldar)[size - 1];
    } else {
        g = store ? rcg_store[size][RCG_MODE_I] :
            rcg_load[rcg_load_index(memop, ext)][RCG_MODE_I];
    }
    rcg_data(&r, RCG_W_D, rt, store);
    rcg_src_sp(&r, RCG_W_N, rn);
    rcg_word(&r, RCG_W_IMM, imm);
    rcg_word_mem(&r, memop, get_mem_index(s));
    rcg_emit(s, g, &r);
    return true;
}

static bool rcg_ldst_pair(DisasContext *s, arg_ldstpair *a, MemOp memop,
                          bool store, bool vector)
{
    unsigned mode = rcg_mode_imm(a->w, a->p);
    const RCGGadget *g;
    RCGInsn r = { };

    if (!rcg_mem_ok(s, memop, NULL)) {
        return false;
    }
    if (vector) {
        g = (store ? rcg_stp_v : rcg_ldp_v)[a->sz - MO_32][mode];
        rcg_data_v(s, &r, RCG_W_D, a->rt);
        rcg_data_v(s, &r, RCG_W_D2, a->rt2);
    } else {
        g = store ? rcg_stp[a->sz - MO_32][mode] :
            rcg_ldp[a->sign ? 2 : a->sz - MO_32][mode];
        rcg_data(&r, RCG_W_D, a->rt, store);
        rcg_data(&r, RCG_W_D2, a->rt2, store);
    }
    rcg_base(&r, a->rn, a->w);
    rcg_word(&r, RCG_W_IMM, (int64_t)a->imm << a->sz);
    rcg_word_mem(&r, memop, get_mem_index(s));
    rcg_emit(s, g, &r);
    if (vector && !store) {
        rcg_clear_high(s, a->rt);
        rcg_clear_high(s, a->rt2);
    }
    return true;
}

/* The base after an LD1 or ST1: plus @total, or plus register @rm. */
static void rcg_post_index(DisasContext *s, int rn, int rm, int total)
{
    if (rm == 31) {
        rcg_alu(s, rcg_alu_i[RCG_ALU_ADD][1], false, true, rn, true, rn, 31,
                total);
    } else {
        rcg_alu(s, rcg_alu_r[RCG_ALU_ADD][1][0], false, true, rn, true, rn, rm,
                0);
    }
}

/*
 * LD1 and ST1 of one to four whole registers, which are bytes in the same
 * order whatever their elements are: one gadget for each two registers. As
 * with TCG's ops, the first may be loaded before the next faults.
 */
static bool rcg_ldst1_mult(DisasContext *s, arg_ldst_mult *a, bool store)
{
    MemOp size = a->q ? MO_128 : MO_64;
    MemOp memop = MO_LE | size | MO_ATOM_IFALIGN_PAIR;

    if (a->selem != 1 || s->align_mem || !rcg_mem_ok(s, memop, NULL)) {
        return false;
    }
    for (int r = 0; r < a->rpt; r += 2) {
        const RCGGadget *g;
        bool pair = r + 1 < a->rpt;
        RCGInsn insn = { };

        if (pair) {
            g = (store ? rcg_stp_v : rcg_ldp_v)[size - MO_32][RCG_MODE_I];
            rcg_data_v(s, &insn, RCG_W_D2, (a->rt + r + 1) % 32);
        } else {
            g = (store ? rcg_store_v : rcg_load_v)[size][RCG_MODE_I];
        }
        rcg_data_v(s, &insn, RCG_W_D, (a->rt + r) % 32);
        rcg_base(&insn, a->rn, false);
        rcg_word(&insn, RCG_W_IMM, r << size);
        rcg_word_mem(&insn, memop, get_mem_index(s));
        rcg_emit(s, g, &insn);
    }
    for (int r = 0; r < a->rpt && !store; r++) {
        rcg_clear_high(s, (a->rt + r) % 32);
    }
    if (a->p) {
        rcg_post_index(s, a->rn, a->rm, a->rpt << size);
    }
    return true;
}

static bool rcg_do_ld1r(DisasContext *s, arg_LD_single_repl *a, MemOp memop)
{
    RCGInsn r = { };

    if (a->selem != 1 || !rcg_mem_ok(s, memop, NULL)) {
        return false;
    }
    rcg_data_v(s, &r, RCG_W_D, a->rt);
    rcg_base(&r, a->rn, false);
    rcg_word(&r, RCG_W_IMM, 0);
    rcg_word_mem(&r, memop, get_mem_index(s));
    rcg_emit(s, rcg_ld1r[a->scale][a->q], &r);
    rcg_clear_high(s, a->rt);
    if (a->p) {
        rcg_post_index(s, a->rn, a->rm, 1 << a->scale);
    }
    return true;
}

static bool rcg_ld_lit(DisasContext *s, int rt, int64_t diff, MemOp memop,
                       bool vector)
{
    RCGInsn r = { };

    if (!rcg_mem_ok(s, memop, NULL) || !rcg_pc(s, &r, RCG_W_IMM, diff)) {
        return false;
    }
    rcg_word(&r, RCG_W_N, offsetof(CPUARMState, pc));
    rcg_word_mem(&r, memop, get_mem_index(s));
    if (vector) {
        rcg_data_v(s, &r, RCG_W_D, rt);
        rcg_emit(s, rcg_load_v[memop & MO_SIZE][RCG_MODE_I], &r);
        rcg_clear_high(s, rt);
    } else {
        rcg_dst(&r, RCG_W_D, rt);
        rcg_emit(s, rcg_load[rcg_load_index(memop, false)][RCG_MODE_I], &r);
    }
    return true;
}

/*
 * Exclusives and atomics
 *
 * Their gadgets send a misaligned address to cputlb, which knows from the
 * MemOp whether that is a fault. They acquire and release, and do not order
 * what is before them with what is after them, as TCG's atomic operations do.
 * Where the guest relies on that, a barrier follows.
 */

/* Whether other CPUs may run at the same time as this code. */
static bool rcg_parallel(DisasContext *s)
{
    return tb_cflags(s->base.tb) & CF_PARALLEL;
}

static bool rcg_atomic_op(DisasContext *s, const RCGGadget *g, int rd, int rt,
                          int rn, MemOp memop, RCGInsn *r)
{
    bool align;

    if (!rcg_mem_ok(s, memop, &align)) {
        return false;
    }
    rcg_dst(r, RCG_W_D, rd);
    rcg_src(r, RCG_W_A, rt);
    rcg_src_sp(r, RCG_W_N, rn);
    rcg_word_mem(r, memop, get_mem_index(s));
    rcg_emit(s, g, r);
    return true;
}

static bool rcg_load_exclusive(DisasContext *s, int rt, int rn, MemOp memop)
{
    RCGInsn r = { };

    rcg_out(&r, tcgv_i64_temp(cpu_exclusive_val));
    rcg_out(&r, tcgv_i64_temp(cpu_exclusive_addr));
    return rcg_atomic_op(s, rcg_ldxr[memop & MO_SIZE], rt, 31, rn, memop, &r);
}

static bool rcg_store_exclusive(DisasContext *s, int rs, int rt, int rn,
                                MemOp memop)
{
    RCGInsn r = { };

    rcg_in(&r, tcgv_i64_temp(cpu_exclusive_val));
    rcg_in(&r, tcgv_i64_temp(cpu_exclusive_addr));
    rcg_out(&r, tcgv_i64_temp(cpu_exclusive_addr));
    if (!rcg_atomic_op(s, rcg_stxr[rcg_parallel(s)][memop & MO_SIZE], rs, rt,
                       rn, memop, &r)) {
        return false;
    }
    if (extract32(s->insn, 15, 1)) {
        /* As trans_STLR() does after a store-release. */
        tcg_gen_mb(TCG_MO_ALL | TCG_BAR_SC);
    }
    return true;
}

static bool rcg_compare_and_swap(DisasContext *s, int rs, int rt, int rn,
                                 MemOp memop)
{
    RCGInsn r = { };

    if (rs == 31) {
        return false;
    }
    rcg_in(&r, tcgv_i64_temp(cpu_X[rs]));
    if (!rcg_atomic_op(s, rcg_cas[rcg_parallel(s)][memop & MO_SIZE], rs, rt,
                       rn, memop, &r)) {
        return false;
    }
    /* With acquire and release semantics, it is a full barrier. */
    tcg_gen_mb(TCG_MO_ALL | TCG_BAR_SC);
    return true;
}

/* LDADD and its like: @op is RCG_ATOMIC_*, or -1 if there is no gadget. */
static bool rcg_atomic_ld(DisasContext *s, int op, int rt, int rs, int rn,
                          MemOp memop)
{
    RCGInsn r = { };

    if (op < 0 ||
        !rcg_atomic_op(s, rcg_atomic[rcg_parallel(s)][op][memop & MO_SIZE],
                       rt, rs, rn, memop, &r)) {
        return false;
    }
    /* As for CAS. */
    tcg_gen_mb(TCG_MO_ALL | TCG_BAR_SC);
    return true;
}

/*
 * Advanced SIMD and floating point
 */

static bool decode_esz_idx(int imm, MemOp *pesz, unsigned *pidx);

/* A word that is the env offset of element @idx of V register @reg. */
static void rcg_element(DisasContext *s, RCGInsn *r, unsigned word, int reg,
                        unsigned idx, MemOp esz)
{
    rcg_word(r, word, vec_reg_offset(s, reg, idx, esz));
}

/*
 * What copies between general registers, V registers and their elements, and
 * from immediates: the gadget, with @r filled in, or NULL.
 */
static const RCGGadget *rcg_simd_copy(DisasContext *s, uint32_t insn,
                                      RCGInsn *r)
{
    int rd = extract32(insn, 0, 5), rn = extract32(insn, 5, 5);
    int imm5 = extract32(insn, 16, 5);
    bool q = extract32(insn, 30, 1);
    MemOp esz = MO_64;
    unsigned idx = 0;

    rcg_data_v(s, r, RCG_W_D, rd);
    if ((insn & 0x9fe08400) == 0x0e000400 ||
        (insn & 0xffe0fc00) == 0x5e000400) {
        int imm4 = extract32(insn, 11, 4);

        if (!decode_esz_idx(imm5, &esz, &idx)) {
            return NULL;
        }
        if (insn & (1 << 29)) {
            /* INS (element) */
            rcg_element(s, r, RCG_W_N, rn, imm4 >> esz, esz);
            return rcg_ins[esz][idx];
        }
        if (insn & (1 << 28)) {
            /* DUP (element), scalar */
            rcg_element(s, r, RCG_W_N, rn, idx, esz);
            return rcg_dup_s[esz];
        }
        switch (imm4) {
        case 0: /* DUP (element) */
            rcg_element(s, r, RCG_W_N, rn, idx, esz);
            return rcg_dup[esz][q];
        case 1: /* DUP (general) */
            rcg_src(r, RCG_W_N, rn);
            return rcg_dup[esz][q];
        case 3: /* INS (general) */
            rcg_src(r, RCG_W_N, rn);
            return rcg_ins[esz][idx];
        case 5: /* SMOV */
            rcg_dst(r, RCG_W_XD, rd);
            rcg_element(s, r, RCG_W_N, rn, idx, esz);
            return rcg_smov[esz][q];
        case 7: /* UMOV */
            rcg_dst(r, RCG_W_XD, rd);
            rcg_element(s, r, RCG_W_N, rn, idx, esz);
            return rcg_umov[esz];
        }
        return NULL;
    }
    if ((insn & 0x9ff80c00) == 0x0f000400) {
        /* MOVI, MVNI, ORR, BIC and FMOV (vector, immediate) */
        int abcdefgh = extract32(insn, 16, 3) << 5 | rn;
        int cmode = extract32(insn, 12, 4), op = extract32(insn, 29, 1);

        rcg_word(r, RCG_W_IMM64, asimd_imm_const(abcdefgh, cmode, op));
        return rcg_modified[(cmode & 1) && cmode < 12 ? 1 + op : 0][q];
    }
    if ((insn & 0xffa01fe0) == 0x1e201000) {
        /* FMOV (scalar, immediate) */
        esz = extract32(insn, 22, 1) ? MO_64 : MO_32;
        rcg_word(r, RCG_W_IMM64,
                 vfp_expand_imm(esz, extract32(insn, 13, 8)));
        return rcg_modified[0][0];
    }
    switch (insn & 0xfffffc00) {
    case 0x1e204000: /* FMOV Sd, Sn */
        esz = MO_32;
        /* fall through */
    case 0x1e604000: /* FMOV Dd, Dn */
        rcg_element(s, r, RCG_W_N, rn, 0, esz);
        return rcg_dup_s[esz];
    case 0x1e270000: /* FMOV Sd, Wn */
        esz = MO_32;
        /* fall through */
    case 0x9e670000: /* FMOV Dd, Xn */
        rcg_src(r, RCG_W_N, rn);
        return rcg_dup_s[esz];
    case 0x9eaf0000: /* FMOV Vd.D[1], Xn */
        rcg_src(r, RCG_W_N, rn);
        return rcg_ins[MO_64][1];
    case 0x1e260000: /* FMOV Wd, Sn */
        esz = MO_32;
        /* fall through */
    case 0x9e660000: /* FMOV Xd, Dn */
    case 0x9eae0000: /* FMOV Xd, Vn.D[1] */
        rcg_dst(r, RCG_W_XD, rd);
        rcg_element(s, r, RCG_W_N, rn, insn == (insn | 0x00080000), esz);
        return rcg_umov[esz];
    }
    return NULL;
}

static uint32_t rcg_simd_hash(uint32_t key, unsigned mask)
{
    return ((key ^ mask) * 0x9e3779b1u) >> (32 - RCG_SIMD_HASH_BITS);
}

static const RCGSimd *rcg_simd_find(uint32_t insn)
{
    for (unsigned i = 0; i < ARRAY_SIZE(rcg_simd_masks); i++) {
        uint32_t key = insn & rcg_simd_masks[i];
        uint32_t at = rcg_simd_hash(key, i);

        while (rcg_simd_table[at].gadget) {
            if (rcg_simd_table[at].key == key && rcg_simd_table[at].mask == i) {
                return &rcg_simd_table[at];
            }
            at = (at + 1) % ARRAY_SIZE(rcg_simd_table);
        }
    }
    return NULL;
}

/* Sets operand word @name, from where @insn has such an operand. */
static void rcg_simd_word(DisasContext *s, RCGInsn *r, unsigned name,
                          uint32_t insn, unsigned flags)
{
    int rd = extract32(insn, 0, 5), rn = extract32(insn, 5, 5);
    int rm = extract32(insn, 16, 5);

    switch (name) {
    case RCG_W_D:
        rcg_data_v(s, r, name, rd);
        break;
    case RCG_W_N:
        rcg_data_v(s, r, name, rn);
        break;
    case RCG_W_N2:
        rcg_data_v(s, r, name, (rn + 1) % 32);
        break;
    case RCG_W_M:
        rcg_data_v(s, r, name, rm);
        break;
    case RCG_W_A:
        rcg_data_v(s, r, name, extract32(insn, 10, 5));
        break;
    case RCG_W_XD:
        rcg_dst(r, name, rd);
        break;
    case RCG_W_XN:
        rcg_src(r, name, rn);
        break;
    case RCG_W_NZCV:
        rcg_word(r, name, (int32_t)(insn << 28));
        break;
    case RCG_W_SH:
    case RCG_W_MASK:
    {
        /* The highest bit of immh that is set says the size. */
        int imm = extract32(insn, 16, 7);
        int esize = 8 << (28 - clz32(imm));
        int count = flags & RCG_SIMD_RIGHT ? 2 * esize - imm : imm - esize;

        if (name == RCG_W_SH) {
            /* A shift to the left by a negative amount goes right. */
            rcg_word(r, name, flags & RCG_SIMD_RIGHT ? -count : count);
        } else if (count == esize) {
            rcg_word(r, name, 0);
        } else {
            /* The bits of an element that the shifted ones take. */
            rcg_word(r, name, MAKE_64BIT_MASK(flags & RCG_SIMD_RIGHT ? 0
                                                                     : count,
                                              esize - count));
        }
        break;
    }
    case RCG_W_ELT:
    {
        MemOp esz = extract32(insn, 22, 2);
        int hlm = extract32(insn, 11, 1) << 2 | extract32(insn, 20, 2);

        rcg_element(s, r, name, esz == MO_16 ? rm % 16 : rm,
                    hlm >> (esz - MO_16), esz);
        break;
    }
    default:
        g_assert_not_reached();
    }
}

/*
 * The hook for all of these but loads and stores. fp_access_check() is what
 * their trans_*() functions call when nothing is left to check, and if it
 * returns false they emit nothing.
 */
static bool rcg_simd(DisasContext *s)
{
    const uint32_t insn = s->insn;
    const RCGGadget *g;
    unsigned flags = 0;
    bool writes_v = false;
    RCGInsn r = { };

    /* Loads, stores and SVE also check for access, but are not here. */
    if (extract32(insn, 25, 3) != 7 || !rcg_ok(s)) {
        return false;
    }
    g = rcg_simd_copy(s, insn, &r);
    if (!g) {
        const unsigned crypto = CPUINFO_AES | CPUINFO_PMULL | CPUINFO_SHA;
        const RCGSimd *e = rcg_simd_find(insn);

        if (!e) {
            return false;
        }
        flags = e->flags;
        if (((flags & RCG_SIMD_FP) &&
             (s->fpcr_ah || s->fpcr_nep || s->fpcr_fiz)) ||
            ((flags & RCG_SIMD_CRYPTO) && (cpuinfo & crypto) != crypto)) {
            return false;
        }
        g = &rcg_gadgets[e->gadget];
        r = (RCGInsn){ };
        for (int i = 0; i < RCG_MAX_WORDS && g->words[i] != RCG_W_END; i++) {
            rcg_simd_word(s, &r, g->words[i], insn, flags);
        }
    }
    if (flags & RCG_SIMD_FLAGS_IN) {
        rcg_flags_in(&r);
    }
    if (flags & RCG_SIMD_FLAGS_OUT) {
        rcg_flags_out(&r);
    }
    for (int i = 0; i < RCG_MAX_WORDS && g->words[i] != RCG_W_END; i++) {
        writes_v |= g->words[i] == RCG_W_D;
    }
    rcg_emit(s, g, &r);
    if (writes_v) {
        rcg_clear_high(s, extract32(insn, 0, 5));
    }
    return true;
}

#else

/* What trans_*() functions name to say which gadget, without RCG. */
enum {
    RCG_ALU_AND, RCG_ALU_ORR, RCG_ALU_EOR, RCG_ALU_ANDS,
    RCG_ALU_BIC, RCG_ALU_ORN, RCG_ALU_EON, RCG_ALU_BICS,
    RCG_ATOMIC_LDADD, RCG_ATOMIC_LDCLR, RCG_ATOMIC_LDEOR, RCG_ATOMIC_LDSET,
    RCG_ATOMIC_SWP,
};

#define rcg_simd(...)           false
#define rcg_addsub_imm(...)     false
#define rcg_addsub_reg(...)     false
#define rcg_addsub_ext(...)     false
#define rcg_logic_imm(...)      false
#define rcg_logic_reg(...)      false
#define rcg_do_rrr(...)         false
#define rcg_do_rr(...)          false
#define rcg_mulh(...)           false
#define rcg_muladd(...)         false
#define rcg_adc_sbc(...)        false
#define rcg_movi(...)           false
#define rcg_do_movk(...)        false
#define rcg_do_adr(...)         false
#define rcg_bitfield(...)       false
#define rcg_do_extr(...)        false
#define rcg_do_csel(...)        false
#define rcg_do_ccmp(...)        false
#define rcg_branch(...)         false
#define rcg_b_cond(...)         false
#define rcg_indirect(...)       false
#define rcg_ldst_imm(...)       false
#define rcg_ldst_imm_v(...)     false
#define rcg_ldst_reg(...)       false
#define rcg_ldst_ordered(...)   false
#define rcg_ldst_pair(...)      false
#define rcg_ldst1_mult(...)     false
#define rcg_do_ld1r(...)        false
#define rcg_ld_lit(...)         false
#define rcg_load_exclusive(...)     false
#define rcg_store_exclusive(...)    false
#define rcg_compare_and_swap(...)   false
#define rcg_atomic_ld(...)          false

#endif /* TCG_HAVE_RCG */
