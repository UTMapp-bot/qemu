/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * RCG for m68k: under TCTI, an instruction that rcg-gen.py has a gadget for
 * becomes one rich op in place of its TCG ops. See docs/devel/tcg-rcg.rst.
 *
 * rcg_insn() has a function here for some of the functions of opcode_table,
 * so an instruction gets here only if the CPU has it. It takes the instruction
 * if it can, or puts everything back and leaves it to TCG's ops, which also
 * raise the exceptions for operands that are not allowed.
 */

#if defined(TCG_HAVE_RCG) && !defined(CONFIG_USER_ONLY)

#include "tcg/rcg-insn.h"
#include "rcg-table.c.inc"

/* An operand, as the names of the gadgets have it. */
typedef struct RCGOperandInfo {
    enum RCGOperand kind;
    /* A register of its own or for the address, and the index: see rcg_reg() */
    int8_t reg, index;
    uint8_t shift, step;
    /* It is what the operand points at that has the address: for JMP alone */
    bool indirect;
    /* The immediate or the displacement */
    int32_t value;
} RCGOperandInfo;

/* In place of a register, one that always reads as 0. */
#define RCG_NO_REG (-1)
/* An address register, where 0 to 7 are the data registers. */
#define RCG_AREG(N) ((N) + 8)

static TCGTemp *rcg_reg(int reg)
{
    return tcgv_i32_temp(reg < 8 ? cpu_dregs[reg] : cpu_aregs[reg - 8]);
}

static TCGTemp *rcg_state(int i)
{
    switch (i) {
    case RCG_STATE_PC:
        return tcgv_i32_temp(QREG_PC);
    case RCG_STATE_A7:
        return tcgv_i32_temp(cpu_aregs[7]);
    case RCG_STATE_CC_OP:
        return tcgv_i32_temp(QREG_CC_OP);
    case RCG_STATE_X:
        return tcgv_i32_temp(QREG_CC_X);
    case RCG_STATE_N:
        return tcgv_i32_temp(QREG_CC_N);
    case RCG_STATE_V:
        return tcgv_i32_temp(QREG_CC_V);
    case RCG_STATE_C:
        return tcgv_i32_temp(QREG_CC_C);
    case RCG_STATE_Z:
        return tcgv_i32_temp(QREG_CC_Z);
    default:
        g_assert_not_reached();
    }
}

/* Sets the operand word @name to where env has the register. */
static void rcg_word_reg(RCGInsn *r, unsigned name, int reg)
{
    rcg_word(r, name, reg == RCG_NO_REG ? RCG_ZERO_OFS :
             rcg_env_ofs(rcg_reg(reg)));
}

/* Names the registers whose words are in @words. */
static void rcg_note_regs(RCGInsn *r, uint32_t words,
                          void (*note)(RCGInsn *, TCGTemp *))
{
    for (; words; words &= words - 1) {
        int64_t ofs = r->value[ctz32(words)];

        if (ofs == offsetof(CPUM68KState, pc)) {
            note(r, tcgv_i32_temp(QREG_PC));
        } else if (ofs != RCG_ZERO_OFS) {
            note(r, rcg_reg(ofs / 4));
        }
    }
}

/* Names all globals that the gadget @g reads and writes. */
static void rcg_note_all(RCGInsn *r, int g)
{
    rcg_note_regs(r, rcg_info[g].words_in, rcg_in);
    rcg_note_regs(r, rcg_info[g].words_out, rcg_out);
    for (uint32_t m = rcg_info[g].in; m; m &= m - 1) {
        rcg_in(r, rcg_state(ctz32(m)));
    }
    for (uint32_t m = rcg_info[g].out; m; m &= m - 1) {
        rcg_out(r, rcg_state(ctz32(m)));
    }
    r->raises = rcg_info[g].raises;
}

static bool rcg_put(DisasContext *s, int g, RCGInsn *r)
{
    rcg_note_all(r, g);
    /* The gadgets have the barriers of their accesses: Body.fence() */
    rcg_gen_ordered(&rcg_gadgets[g], r, s->base.pc_next);
    return true;
}

/* The words of an access to guest memory, if a gadget can make it. */
static bool rcg_access(DisasContext *s, RCGInsn *r, int opsize)
{
    bool align;

    if (!tcg_rich_access(opsize | MO_TE, &align) || align) {
        return false;
    }
    rcg_word_mem(r, opsize | MO_TE, IS_USER(s));
    return true;
}

/* An index register and its scale, from an extension word */
static void rcg_index(RCGOperandInfo *op, uint16_t ext)
{
    op->kind = ext & 0x800 ? RCG_OP_XL : RCG_OP_XW;
    op->index = extract32(ext, 12, 4);
    op->shift = extract32(ext, 9, 2);
}

/*
 * gen_lea_indexed() for a base of op->reg plus op->value. Indirection through
 * memory is left to TCG but for its plainest form, which PLTs use.
 */
static bool rcg_operand_indexed(CPUM68KState *env, DisasContext *s,
                                RCGOperandInfo *op)
{
    uint16_t ext = read_im16(env, s);

    if (!m68k_feature(env, M68K_FEATURE_SCALED_INDEX)) {
        ext &= ~(3 << 9);
    }
    if (!(ext & 0x100)) {
        op->value += (int8_t)ext;
        rcg_index(op, ext);
        return true;
    }
    if (!m68k_feature(env, M68K_FEATURE_EXT_FULL) ||
        ((ext & 3) && (ext & 0x47) != 0x41)) {
        return false;
    }
    op->indirect = ext & 3;
    if (ext & 0x80) {
        op->reg = RCG_NO_REG;
        op->value = 0;
    }
    if ((ext & 0x30) == 0x20) {
        op->value += (int16_t)read_im16(env, s);
    } else if ((ext & 0x30) == 0x30) {
        op->value += read_im32(env, s);
    }
    if (ext & 0x44) {
        op->kind = RCG_OP_D;
    } else {
        rcg_index(op, ext);
    }
    return true;
}

/*
 * Reads the operand that @mode and @reg0 say, with its extension words, as
 * gen_ea_mode() does. Returns false if no gadget takes such a one.
 */
static bool rcg_operand_any(CPUM68KState *env, DisasContext *s, int mode,
                            int reg0, int opsize, RCGOperandInfo *op)
{
    *op = (RCGOperandInfo) {
        .kind = RCG_OP_D,
        .reg = RCG_AREG(reg0),
        .step = opsize_bytes(opsize),
    };
    if (reg0 == 7 && opsize == OS_BYTE) {
        op->step = 2;
    }
    switch (mode) {
    case 0:
        op->reg = reg0;
        /* fallthru */
    case 1:
        op->kind = RCG_OP_R;
        return true;
    case 2:
        return true;
    case 3:
        op->kind = RCG_OP_P;
        return true;
    case 4:
        op->kind = RCG_OP_M;
        return true;
    case 5:
        op->value = (int16_t)read_im16(env, s);
        return true;
    case 6:
        return rcg_operand_indexed(env, s, op);
    default:
        break;
    }
    op->reg = RCG_NO_REG;
    switch (reg0) {
    case 0:
        op->value = (int16_t)read_im16(env, s);
        return true;
    case 1:
        op->value = read_im32(env, s);
        return true;
    case 2:
        op->value = s->pc;
        op->value += (int16_t)read_im16(env, s);
        return true;
    case 3:
        op->value = s->pc;
        return rcg_operand_indexed(env, s, op);
    case 4:
        op->kind = RCG_OP_I;
        switch (opsize) {
        case OS_BYTE:
            op->value = (int8_t)read_im8(env, s);
            return true;
        case OS_WORD:
            op->value = (int16_t)read_im16(env, s);
            return true;
        case OS_LONG:
            op->value = read_im32(env, s);
            return true;
        default:
            break;
        }
        /* fallthru */
    default:
        return false;
    }
}

/* The same, for what takes no indirect one */
static bool rcg_operand(CPUM68KState *env, DisasContext *s, int mode,
                        int reg0, int opsize, RCGOperandInfo *op)
{
    return rcg_operand_any(env, s, mode, reg0, opsize, op) && !op->indirect;
}

/* The operand in the low bits of @insn */
static bool rcg_ea(CPUM68KState *env, DisasContext *s, uint16_t insn,
                   int opsize, RCGOperandInfo *op)
{
    return rcg_operand(env, s, extract32(insn, 3, 3), REG(insn, 0), opsize,
                       op);
}

/* Whether that operand is an immediate, or the condition codes or SR */
static bool rcg_ea_is_im(uint16_t insn)
{
    return (insn & 0x3f) == 0x3c;
}

/*
 * The same as rcg_ea() for an instruction that takes only an address. It must
 * not even read an immediate, which may be on a page that is not there. If
 * @indirect is not NULL, an indirect one is allowed and it says so.
 */
static bool rcg_ea_address(CPUM68KState *env, DisasContext *s, uint16_t insn,
                           RCGOperandInfo *op, bool *indirect)
{
    if (rcg_ea_is_im(insn) ||
        !rcg_operand_any(env, s, extract32(insn, 3, 3), REG(insn, 0), OS_LONG,
                         op)) {
        return false;
    }
    if (!indirect) {
        return !op->indirect;
    }
    *indirect = op->indirect;
    return true;
}

static bool rcg_in_memory(const RCGOperandInfo *op)
{
    return op->kind >= RCG_OP_D;
}

/* Whether @op moves its address register, and that is @reg. */
static bool rcg_changes(const RCGOperandInfo *op, int reg)
{
    return (op->kind == RCG_OP_P || op->kind == RCG_OP_M) && op->reg == reg;
}

/* Sets the words of a source, or of a second operand in memory. */
static void rcg_word_operand(RCGInsn *r, const RCGOperandInfo *op, bool second)
{
    switch (op->kind) {
    case RCG_OP_R:
        rcg_word_reg(r, second ? RCG_W_D : RCG_W_S, op->reg);
        break;
    case RCG_OP_I:
        rcg_word(r, RCG_W_IMM, op->value);
        break;
    case RCG_OP_XW:
    case RCG_OP_XL:
        rcg_word_reg(r, second ? RCG_W_IDX2 : RCG_W_IDX, op->index);
        rcg_word(r, second ? RCG_W_SH2 : RCG_W_SH, op->shift);
        /* fallthru */
    case RCG_OP_D:
        rcg_word(r, second ? RCG_W_DISP2 : RCG_W_DISP, op->value);
        /* fallthru */
    default:
        rcg_word_reg(r, second ? RCG_W_BASE2 : RCG_W_BASE, op->reg);
        rcg_word(r, second ? RCG_W_STEP2 : RCG_W_STEP, op->step);
        break;
    }
}

/* An operation from @src to the register @dreg, or to none if it is -1 */
static bool rcg_to_reg(DisasContext *s, int g, const RCGOperandInfo *src,
                       int dreg, int opsize)
{
    RCGInsn r = { };

    if (!g || (rcg_in_memory(src) && !rcg_access(s, &r, opsize))) {
        return false;
    }
    rcg_word_operand(&r, src, false);
    if (dreg >= 0) {
        rcg_word_reg(&r, RCG_W_D, dreg);
    }
    return rcg_put(s, g, &r);
}

/*
 * Brings the condition codes into CC_OP_FLAGS, before the instruction's own
 * gadget. If that faults, they are so already.
 */
static void rcg_flush_flags(DisasContext *s)
{
    if (s->cc_op != CC_OP_FLAGS) {
        RCGInsn r = { };

        rcg_put(s, rcg_flushes[s->cc_op], &r);
        s->cc_op_synced = s->cc_op == CC_OP_DYNAMIC;
        s->cc_op = CC_OP_FLAGS;
        tcg_set_insn_start_param(s->base.insn_start, 1, CC_OP_FLAGS);
    }
}

static bool rcg_move(CPUM68KState *env, DisasContext *s, uint16_t insn)
{
    static const uint8_t sizes[] = { 0, OS_BYTE, OS_LONG, OS_WORD };
    int opsize = sizes[insn >> 12], mode = extract32(insn, 6, 3);
    RCGOperandInfo src, dst;
    RCGInsn r = { };
    int g;

    if (!rcg_ea(env, s, insn, opsize, &src)) {
        return false;
    }
    if (mode == 1) {
        if (src.kind == RCG_OP_I) {
            opsize = OS_LONG;
        }
        return rcg_to_reg(s, rcg_moveas[opsize][src.kind], &src,
                          RCG_AREG(REG(insn, 9)), opsize);
    }
    if (!rcg_operand(env, s, mode, REG(insn, 9), opsize, &dst)) {
        return false;
    }
    g = rcg_moves[opsize][src.kind][dst.kind];
    if (!g) {
        return false;
    }
    if (rcg_in_memory(&dst) &&
        (rcg_changes(&src, dst.reg) ||
         (dst.kind >= RCG_OP_XW && rcg_changes(&src, dst.index)))) {
        /* The address of the second is with what the first changed. */
        return false;
    }
    if ((rcg_in_memory(&src) || rcg_in_memory(&dst)) &&
        !rcg_access(s, &r, opsize)) {
        return false;
    }
    rcg_word_operand(&r, &src, false);
    rcg_word_operand(&r, &dst, true);
    rcg_put(s, g, &r);
    set_cc_op(s, CC_OP_LOGIC);
    return true;
}

/*
 * dst = dst op src, or for CMP only the flags. @op is what bits 9 to 11 of
 * an instruction with an immediate say.
 */
enum { RCG_OR, RCG_AND, RCG_SUB, RCG_ADD, RCG_EOR = 5, RCG_CMP };

static bool rcg_arith(DisasContext *s, int op, int opsize,
                      const RCGOperandInfo *src, const RCGOperandInfo *dst)
{
    int g = rcg_ariths[op][opsize][src->kind][dst->kind];
    RCGInsn r = { };

    if (!g || ((rcg_in_memory(src) || rcg_in_memory(dst)) &&
               !rcg_access(s, &r, opsize))) {
        return false;
    }
    rcg_word_operand(&r, src, false);
    if (rcg_in_memory(dst)) {
        rcg_word_operand(&r, dst, false);
    } else {
        rcg_word_reg(&r, RCG_W_D, dst->reg);
    }
    rcg_put(s, g, &r);
    switch (op) {
    case RCG_ADD:
        set_cc_op(s, CC_OP_ADDB + opsize);
        break;
    case RCG_SUB:
        set_cc_op(s, CC_OP_SUBB + opsize);
        break;
    case RCG_CMP:
        set_cc_op(s, CC_OP_CMPB + opsize);
        break;
    default:
        set_cc_op(s, CC_OP_LOGIC);
        break;
    }
    return true;
}

/* OR, SUB, CMP, EOR, AND and ADD of a data register and an operand */
static bool rcg_arith_dn(CPUM68KState *env, DisasContext *s, uint16_t insn)
{
    static const uint8_t ops[][2] = {
        [0x8] = { RCG_OR, RCG_OR },
        [0x9] = { RCG_SUB, RCG_SUB },
        [0xb] = { RCG_CMP, RCG_EOR },
        [0xc] = { RCG_AND, RCG_AND },
        [0xd] = { RCG_ADD, RCG_ADD },
    };
    RCGOperandInfo ea, dn = { .kind = RCG_OP_R, .reg = REG(insn, 9) };
    bool to_ea = insn & 0x100;
    int op = ops[insn >> 12][to_ea], opsize = insn_opsize(insn);

    if (!rcg_ea(env, s, insn, opsize, &ea)) {
        return false;
    }
    if (!to_ea) {
        return rcg_arith(s, op, opsize, &ea, &dn);
    }
    return extract32(insn, 3, 3) != 1 && rcg_arith(s, op, opsize, &dn, &ea);
}

/* An immediate, which @value is, and an operand that is no address register */
static bool rcg_arith_value(CPUM68KState *env, DisasContext *s, uint16_t insn,
                            int op, int32_t value)
{
    RCGOperandInfo ea, im = { .kind = RCG_OP_I, .value = value };
    int opsize = insn_opsize(insn);

    return extract32(insn, 3, 3) != 1 &&
        rcg_ea(env, s, insn, opsize, &ea) &&
        rcg_arith(s, op, opsize, &im, &ea);
}

static bool rcg_arith_im(CPUM68KState *env, DisasContext *s, uint16_t insn)
{
    int op = REG(insn, 9);
    RCGOperandInfo im;

    /* No gadget has the condition codes or SR as its operand. */
    return op != 4 && op != 7 && !rcg_ea_is_im(insn) &&
        rcg_operand(env, s, 7, 4, insn_opsize(insn), &im) &&
        rcg_arith_value(env, s, insn, op, im.value);
}

/* reg = base + disp, without flags */
static bool rcg_add_to(DisasContext *s, int reg, int base, int32_t disp)
{
    RCGInsn r = { };

    rcg_word_reg(&r, RCG_W_D, reg);
    rcg_word_reg(&r, RCG_W_BASE, base);
    rcg_word(&r, RCG_W_DISP, disp);
    return rcg_put(s, RCG_G_LEA_D, &r);
}

static bool rcg_addsubq(CPUM68KState *env, DisasContext *s, uint16_t insn)
{
    int im = REG(insn, 9) ? REG(insn, 9) : 8;
    bool sub = insn & 0x100;

    if (extract32(insn, 3, 3) == 1) {
        int reg = RCG_AREG(REG(insn, 0));

        return rcg_add_to(s, reg, reg, sub ? -im : im);
    }
    return rcg_arith_value(env, s, insn, sub ? RCG_SUB : RCG_ADD, im);
}

/* ADDA, SUBA and CMPA */
static bool rcg_arith_an(CPUM68KState *env, DisasContext *s, uint16_t insn)
{
    int op = insn >> 12, reg = RCG_AREG(REG(insn, 9));
    int opsize = insn & 0x100 ? OS_LONG : OS_WORD;
    RCGOperandInfo src, dst = { .kind = RCG_OP_R, .reg = reg };

    if (!rcg_ea(env, s, insn, opsize, &src) || rcg_changes(&src, reg)) {
        return false;
    }
    if (op == 0xb) {
        if (src.kind == RCG_OP_I || opsize == OS_LONG) {
            return rcg_arith(s, RCG_CMP, OS_LONG, &src, &dst);
        }
        if (!rcg_to_reg(s, rcg_cmpas[src.kind], &src, reg, opsize)) {
            return false;
        }
        set_cc_op(s, CC_OP_CMPL);
        return true;
    }
    if (src.kind == RCG_OP_I) {
        return rcg_add_to(s, reg, reg, op == 0xd ? src.value : -src.value);
    }
    return rcg_to_reg(s, rcg_addas[op == 0xd][opsize == OS_LONG][src.kind],
                      &src, reg, opsize);
}

static bool rcg_cmpm(CPUM68KState *env, DisasContext *s, uint16_t insn)
{
    static const uint16_t cmpms[] = {
        RCG_G_CMPM_B, RCG_G_CMPM_W, RCG_G_CMPM_L
    };
    int opsize = insn_opsize(insn);
    RCGOperandInfo src, dst;
    RCGInsn r = { };

    if (REG(insn, 0) == REG(insn, 9) || !rcg_access(s, &r, opsize)) {
        return false;
    }
    rcg_operand(env, s, 3, REG(insn, 0), opsize, &src);
    rcg_operand(env, s, 3, REG(insn, 9), opsize, &dst);
    rcg_word_operand(&r, &src, false);
    rcg_word_operand(&r, &dst, true);
    rcg_put(s, cmpms[opsize], &r);
    set_cc_op(s, CC_OP_CMPB + opsize);
    return true;
}

static bool rcg_tst(CPUM68KState *env, DisasContext *s, uint16_t insn)
{
    int opsize = insn_opsize(insn);
    RCGOperandInfo src;

    if (!rcg_ea(env, s, insn, opsize, &src) ||
        !rcg_to_reg(s, rcg_tsts[opsize][src.kind], &src, -1, opsize)) {
        return false;
    }
    set_cc_op(s, CC_OP_LOGIC);
    return true;
}

/* CLR, which is a move of 0 */
static bool rcg_clr(CPUM68KState *env, DisasContext *s, uint16_t insn)
{
    RCGOperandInfo dst;
    int opsize = insn_opsize(insn), g;
    RCGInsn r = { };

    if (extract32(insn, 3, 3) == 1 || !rcg_ea(env, s, insn, opsize, &dst)) {
        return false;
    }
    g = rcg_moves[opsize][RCG_OP_I][dst.kind];
    if (!g || (rcg_in_memory(&dst) && !rcg_access(s, &r, opsize))) {
        return false;
    }
    rcg_word(&r, RCG_W_IMM, 0);
    rcg_word_operand(&r, &dst, true);
    rcg_put(s, g, &r);
    set_cc_op(s, CC_OP_LOGIC);
    return true;
}

static bool rcg_moveq(CPUM68KState *env, DisasContext *s, uint16_t insn)
{
    RCGInsn r = { };

    rcg_word(&r, RCG_W_IMM, (int8_t)insn);
    rcg_word_reg(&r, RCG_W_D, REG(insn, 9));
    rcg_put(s, RCG_G_MOVE_L_I_R, &r);
    set_cc_op(s, CC_OP_LOGIC);
    return true;
}

/* An operation on a data register alone */
static bool rcg_unary(DisasContext *s, int g, int reg, CCOp cc_op)
{
    RCGInsn r = { };

    rcg_word_reg(&r, RCG_W_D, reg);
    rcg_put(s, g, &r);
    set_cc_op(s, cc_op);
    return true;
}

static bool rcg_neg(CPUM68KState *env, DisasContext *s, uint16_t insn)
{
    static const uint16_t negs[] = { RCG_G_NEG_B, RCG_G_NEG_W, RCG_G_NEG_L };
    int opsize = insn_opsize(insn);

    return extract32(insn, 3, 3) == 0 &&
        rcg_unary(s, negs[opsize], REG(insn, 0), CC_OP_SUBB + opsize);
}

static bool rcg_not(CPUM68KState *env, DisasContext *s, uint16_t insn)
{
    static const uint16_t nots[] = { RCG_G_NOT_B, RCG_G_NOT_W, RCG_G_NOT_L };

    return extract32(insn, 3, 3) == 0 &&
        rcg_unary(s, nots[insn_opsize(insn)], REG(insn, 0), CC_OP_LOGIC);
}

static bool rcg_ext(CPUM68KState *env, DisasContext *s, uint16_t insn)
{
    int op = extract32(insn, 6, 3);

    return rcg_unary(s, op == 2 ? RCG_G_EXT_W : op == 3 ? RCG_G_EXT_L :
                     RCG_G_EXTB_L, REG(insn, 0), CC_OP_LOGIC);
}

static bool rcg_swap(CPUM68KState *env, DisasContext *s, uint16_t insn)
{
    return rcg_unary(s, RCG_G_SWAP, REG(insn, 0), CC_OP_LOGIC);
}

static bool rcg_exg(CPUM68KState *env, DisasContext *s, uint16_t insn)
{
    int mode = extract32(insn, 3, 5);
    RCGInsn r = { };

    /* Two data registers, two address registers, or one of each */
    rcg_word_reg(&r, RCG_W_D, REG(insn, 9) + (mode == 9 ? 8 : 0));
    rcg_word_reg(&r, RCG_W_D2, REG(insn, 0) + (mode == 8 ? 0 : 8));
    return rcg_put(s, RCG_G_EXG, &r);
}

/* ADDX and SUBX of registers */
static bool rcg_addsubx(CPUM68KState *env, DisasContext *s, uint16_t insn)
{
    RCGInsn r = { };

    if (insn_opsize(insn) != OS_LONG) {
        return false;
    }
    rcg_flush_flags(s);
    rcg_word_reg(&r, RCG_W_S, REG(insn, 0));
    rcg_word_reg(&r, RCG_W_D, REG(insn, 9));
    return rcg_put(s, insn & 0x4000 ? RCG_G_ADDX_L : RCG_G_SUBX_L, &r);
}

static bool rcg_negx(CPUM68KState *env, DisasContext *s, uint16_t insn)
{
    RCGInsn r = { };

    if (insn_opsize(insn) != OS_LONG || extract32(insn, 3, 3) != 0) {
        return false;
    }
    rcg_flush_flags(s);
    rcg_word_reg(&r, RCG_W_S, REG(insn, 0));
    return rcg_put(s, RCG_G_NEGX_L, &r);
}

static bool rcg_mulw(CPUM68KState *env, DisasContext *s, uint16_t insn)
{
    bool sign = insn & 0x100;
    RCGOperandInfo src;

    if (!rcg_ea(env, s, insn, OS_WORD, &src)) {
        return false;
    }
    if (!sign) {
        src.value = src.kind == RCG_OP_I ? (uint16_t)src.value : src.value;
    }
    if (!rcg_to_reg(s, rcg_muls[sign][0][src.kind], &src, REG(insn, 9),
                    OS_WORD)) {
        return false;
    }
    set_cc_op(s, CC_OP_LOGIC);
    return true;
}

/* MULU.L and MULS.L with a result of 32 bits */
static bool rcg_mull(CPUM68KState *env, DisasContext *s, uint16_t insn)
{
    uint16_t ext = read_im16(env, s);
    RCGOperandInfo src;

    if ((ext & 0x400) ||
        !rcg_ea(env, s, insn, OS_LONG, &src) ||
        !rcg_to_reg(s, rcg_muls[extract32(ext, 11, 1)][1][src.kind], &src,
                    REG(ext, 12), OS_LONG)) {
        return false;
    }
    set_cc_op(s, CC_OP_FLAGS);
    return true;
}

/* DIVU.L and DIVS.L of 32 by 32 bits in registers */
static bool rcg_divl(CPUM68KState *env, DisasContext *s, uint16_t insn)
{
    uint16_t ext = read_im16(env, s);
    RCGInsn r = { };

    if ((ext & 0x400) ||
        extract32(insn, 3, 3) != 0) {
        return false;
    }
    rcg_word_reg(&r, RCG_W_S, REG(insn, 0));
    rcg_word_reg(&r, RCG_W_D, REG(ext, 12));
    rcg_word_reg(&r, RCG_W_D2, REG(ext, 0));
    rcg_word(&r, RCG_W_ILEN, s->pc - s->base.pc_next);
    rcg_put(s, ext & 0x800 ? RCG_G_DIVS_L : RCG_G_DIVU_L, &r);
    set_cc_op(s, CC_OP_FLAGS);
    return true;
}

/* All shifts and rotations of a register but those through X */
static bool rcg_shift(CPUM68KState *env, DisasContext *s, uint16_t insn)
{
    bool by_reg = insn & 0x20, left = insn & 0x100;
    int g = rcg_shifts[extract32(insn, 3, 2)][left][insn_opsize(insn)][by_reg];
    RCGInsn r = { };

    if (!g) {
        return false;
    }
    rcg_word_reg(&r, RCG_W_D, REG(insn, 0));
    if (by_reg) {
        rcg_word_reg(&r, RCG_W_S, REG(insn, 9));
    } else {
        rcg_word(&r, RCG_W_IMM, REG(insn, 9) ? REG(insn, 9) : 8);
    }
    rcg_put(s, g, &r);
    set_cc_op(s, CC_OP_FLAGS);
    return true;
}

/* BTST, BCHG, BCLR and BSET of the bit @num, or if @reg of that in Dnum */
static bool rcg_bitop(CPUM68KState *env, DisasContext *s, uint16_t insn,
                      bool reg, int num)
{
    RCGOperandInfo dst;
    RCGInsn r = { };
    int g;

    if (extract32(insn, 3, 3) == 1 || !rcg_ea(env, s, insn, OS_BYTE, &dst)) {
        return false;
    }
    g = rcg_bits[extract32(insn, 6, 2)][reg][dst.kind];
    if (!g || (rcg_in_memory(&dst) && !rcg_access(s, &r, OS_BYTE))) {
        return false;
    }
    rcg_flush_flags(s);
    if (reg) {
        rcg_word_reg(&r, RCG_W_S, num);
    } else {
        rcg_word(&r, RCG_W_BIT, num & (rcg_in_memory(&dst) ? 7 : 31));
    }
    if (rcg_in_memory(&dst)) {
        rcg_word_operand(&r, &dst, false);
    } else {
        rcg_word_reg(&r, RCG_W_D, dst.reg);
    }
    return rcg_put(s, g, &r);
}

static bool rcg_bitop_reg(CPUM68KState *env, DisasContext *s, uint16_t insn)
{
    return rcg_bitop(env, s, insn, true, REG(insn, 9));
}

static bool rcg_bitop_im(CPUM68KState *env, DisasContext *s, uint16_t insn)
{
    uint16_t num = read_im16(env, s);

    return !(num & 0xfe00) &&
        rcg_bitop(env, s, insn, false, num);
}

static bool rcg_scc(CPUM68KState *env, DisasContext *s, uint16_t insn)
{
    int cond = extract32(insn, 8, 4);
    RCGInsn r = { };

    if (s->cc_op == CC_OP_DYNAMIC && cond > 1) {
        rcg_flush_flags(s);
    }
    if (extract32(insn, 3, 3) != 0 || !rcg_sets[s->cc_op][cond]) {
        return false;
    }
    rcg_word_reg(&r, RCG_W_D, REG(insn, 0));
    return rcg_put(s, rcg_sets[s->cc_op][cond], &r);
}

static void rcg_put_br(DisasContext *s, int g, RCGInsn *r, TCGLabel *l)
{
    rcg_note_all(r, g);
    rcg_gen_br(&rcg_gadgets[g], r, l, RCG_JUMPS_START, s->base.pc_next);
}

static bool rcg_push(DisasContext *s, uint32_t value)
{
    RCGInsn r = { };

    if (!rcg_access(s, &r, OS_LONG)) {
        return false;
    }
    rcg_word(&r, RCG_W_IMM, (int32_t)value);
    return rcg_put(s, RCG_G_PEA_I, &r);
}

static bool rcg_branch(CPUM68KState *env, DisasContext *s, uint16_t insn)
{
    int cond = extract32(insn, 8, 4), g;
    uint32_t base = s->pc;
    int32_t offset = (int8_t)insn;
    RCGInsn r = { };
    TCGLabel *l1;

    if (cond == 0) {
        return false;
    }
    if (offset == 0) {
        offset = (int16_t)read_im16(env, s);
    } else if (offset == -1) {
        offset = read_im32(env, s);
    }
    if (cond == 1) {
        if (!rcg_push(s, s->pc)) {
            return false;
        }
        update_cc_op(s);
        gen_jmp_tb(s, 0, base + offset, s->base.pc_next);
        return true;
    }
    if (s->cc_op == CC_OP_DYNAMIC) {
        rcg_flush_flags(s);
    }
    g = rcg_branches[s->cc_op][cond ^ 1];
    if (!g) {
        return false;
    }
    l1 = gen_new_label();
    rcg_put_br(s, g, &r, l1);
    s->cc_op_synced = 1;
    gen_jmp_tb(s, 1, base + offset, s->base.pc_next);
    gen_set_label(l1);
    gen_jmp_tb(s, 0, s->pc, s->base.pc_next);
    return true;
}

/* Sets the word for CC_OP and returns true if the gadget must store it. */
static bool rcg_word_cc_op(DisasContext *s, RCGInsn *r)
{
    if (s->cc_op_synced) {
        return false;
    }
    s->cc_op_synced = 1;
    rcg_word(r, RCG_W_CCOP, s->cc_op);
    return true;
}

/* DBF */
static bool rcg_dbcc(CPUM68KState *env, DisasContext *s, uint16_t insn)
{
    uint32_t base = s->pc;
    RCGInsn r = { };
    TCGLabel *l1;
    int16_t offset;

    if (extract32(insn, 8, 4) != 1) {
        return false;
    }
    offset = read_im16(env, s);
    l1 = gen_new_label();
    rcg_word_reg(&r, RCG_W_D, REG(insn, 0));
    rcg_put_br(s, rcg_word_cc_op(s, &r) ? RCG_G_DBF_CC : RCG_G_DBF, &r, l1);
    gen_jmp_tb(s, 1, base + offset, s->base.pc_next);
    gen_set_label(l1);
    gen_jmp_tb(s, 0, s->pc, s->base.pc_next);
    return true;
}

static bool rcg_lea(CPUM68KState *env, DisasContext *s, uint16_t insn)
{
    RCGOperandInfo src;
    int g;

    if (extract32(insn, 3, 3) < 2 || !rcg_ea_address(env, s, insn, &src, NULL)) {
        return false;
    }
    g = rcg_leas[src.kind];
    if (g == RCG_G_LEA_D && src.reg == RCG_NO_REG) {
        src.kind = RCG_OP_I;
        g = RCG_G_MOVEA_L_I;
    }
    return rcg_to_reg(s, g, &src, RCG_AREG(REG(insn, 9)), OS_LONG);
}

static bool rcg_pea(CPUM68KState *env, DisasContext *s, uint16_t insn)
{
    RCGOperandInfo src;
    RCGInsn r = { };

    if (!rcg_ea_address(env, s, insn, &src, NULL) ||
        !rcg_peas[src.kind] || !rcg_access(s, &r, OS_LONG)) {
        return false;
    }
    if (src.kind == RCG_OP_D && src.reg == RCG_NO_REG) {
        return rcg_push(s, src.value);
    }
    rcg_word_operand(&r, &src, false);
    return rcg_put(s, rcg_peas[src.kind], &r);
}

/* JMP and JSR */
static bool rcg_jump(CPUM68KState *env, DisasContext *s, uint16_t insn)
{
    bool jsr = !(insn & 0x40), indirect;
    RCGOperandInfo to;
    RCGInsn r = { };

    if (!rcg_ea_address(env, s, insn, &to, &indirect) || !rcg_leas[to.kind]) {
        return false;
    }
    if (indirect) {
        if (jsr || !rcg_access(s, &r, OS_LONG)) {
            return false;
        }
        rcg_word_operand(&r, &to, false);
        rcg_put(s, rcg_word_cc_op(s, &r) ? RCG_G_JMP_IND_CC : RCG_G_JMP_IND,
                &r);
        s->base.is_jmp = DISAS_JUMP;
        return true;
    }
    if (to.kind == RCG_OP_D && to.reg == RCG_NO_REG) {
        if (jsr && !rcg_push(s, s->pc)) {
            return false;
        }
        update_cc_op(s);
        gen_jmp_tb(s, 0, to.value, s->base.pc_next);
        return true;
    }
    if (jsr && (to.kind != RCG_OP_D || !rcg_access(s, &r, OS_LONG))) {
        return false;
    }
    rcg_word_operand(&r, &to, false);
    if (jsr) {
        rcg_word(&r, RCG_W_IMM, (int32_t)s->pc);
        rcg_put(s, rcg_word_cc_op(s, &r) ? RCG_G_JSR_CC : RCG_G_JSR, &r);
    } else {
        update_cc_op(s);
        rcg_word(&r, RCG_W_D, offsetof(CPUM68KState, pc));
        rcg_put(s, rcg_leas[to.kind], &r);
    }
    s->base.is_jmp = DISAS_JUMP;
    return true;
}

static bool rcg_rts(CPUM68KState *env, DisasContext *s, uint16_t insn)
{
    RCGInsn r = { };

    if (!rcg_access(s, &r, OS_LONG)) {
        return false;
    }
    rcg_put(s, rcg_word_cc_op(s, &r) ? RCG_G_RTS_CC : RCG_G_RTS, &r);
    s->base.is_jmp = DISAS_JUMP;
    return true;
}

static bool rcg_link(CPUM68KState *env, DisasContext *s, uint16_t insn)
{
    bool is_long = !(insn & 0x40);
    RCGInsn r = { };

    if (REG(insn, 0) == 7 || !rcg_access(s, &r, OS_LONG)) {
        return false;
    }
    rcg_word_reg(&r, RCG_W_D, RCG_AREG(REG(insn, 0)));
    rcg_word(&r, RCG_W_DISP, is_long ? (int32_t)read_im32(env, s) :
             (int16_t)read_im16(env, s));
    return rcg_put(s, RCG_G_LINK, &r);
}

static bool rcg_unlk(CPUM68KState *env, DisasContext *s, uint16_t insn)
{
    RCGInsn r = { };

    if (!rcg_access(s, &r, OS_LONG)) {
        return false;
    }
    rcg_word_reg(&r, RCG_W_D, RCG_AREG(REG(insn, 0)));
    return rcg_put(s, RCG_G_UNLK, &r);
}

/* MOVEM.L */
static bool rcg_movem(CPUM68KState *env, DisasContext *s, uint16_t insn)
{
    bool load = insn & 0x400;
    uint16_t mask = read_im16(env, s);
    RCGOperandInfo ea;
    RCGInsn r = { };
    uint64_t list = 0;
    int g, n = 0;

    if (!(insn & 0x40) || !rcg_ea_address(env, s, insn, &ea, NULL)) {
        return false;
    }
    if (ea.kind == RCG_OP_M) {
        /* The list has the registers in the reverse order. */
        mask = revbit16(mask);
        if (mask & (1 << ea.reg)) {
            return false;
        }
    }
    g = rcg_movems[load][ea.kind][ctpop16(mask)];
    if (!g || !rcg_access(s, &r, OS_LONG)) {
        return false;
    }
    for (int i = 0; i < 16; i++) {
        if (mask & (1 << i)) {
            list |= (uint64_t)i << (4 * n++);
            (load ? rcg_out : rcg_in)(&r, rcg_reg(i));
        }
    }
    rcg_word(&r, RCG_W_LIST, list);
    rcg_word_operand(&r, &ea, false);
    return rcg_put(s, g, &r);
}

/* CC_OP for what comes after the TB */
static bool rcg_update_cc_op(DisasContext *s)
{
    RCGInsn r = { };

    if (!rcg_usable(s->base.plugin_enabled)) {
        return false;
    }
    rcg_word(&r, RCG_W_CCOP, s->cc_op);
    return rcg_put(s, RCG_G_SET_CC_OP, &r);
}

typedef bool (*rcg_proc)(CPUM68KState *env, DisasContext *s, uint16_t insn);

/* What takes the instructions of a function of opcode_table */
static const struct {
    disas_proc disas;
    rcg_proc rcg;
} rcg_procs[] = {
    /* An entry of rcg_table that is 0 is for none. */
    { },
    { disas_move, rcg_move },
    { disas_moveq, rcg_moveq },
    { disas_lea, rcg_lea },
    { disas_addsub, rcg_arith_dn },
    { disas_and, rcg_arith_dn },
    { disas_or, rcg_arith_dn },
    { disas_eor, rcg_arith_dn },
    { disas_cmp, rcg_arith_dn },
    { disas_adda, rcg_arith_an },
    { disas_suba, rcg_arith_an },
    { disas_cmpa, rcg_arith_an },
    { disas_addsubq, rcg_addsubq },
    { disas_arith_im, rcg_arith_im },
    { disas_cmpm, rcg_cmpm },
    { disas_tst, rcg_tst },
    { disas_clr, rcg_clr },
    { disas_neg, rcg_neg },
    { disas_not, rcg_not },
    { disas_ext, rcg_ext },
    { disas_swap, rcg_swap },
    { disas_exg_dd, rcg_exg },
    { disas_exg_aa, rcg_exg },
    { disas_exg_da, rcg_exg },
    { disas_addx_reg, rcg_addsubx },
    { disas_subx_reg, rcg_addsubx },
    { disas_negx, rcg_negx },
    { disas_mulw, rcg_mulw },
    { disas_mull, rcg_mull },
    { disas_divl, rcg_divl },
    { disas_shift8_im, rcg_shift },
    { disas_shift16_im, rcg_shift },
    { disas_shift_im, rcg_shift },
    { disas_shift8_reg, rcg_shift },
    { disas_shift16_reg, rcg_shift },
    { disas_shift_reg, rcg_shift },
    { disas_rotate8_im, rcg_shift },
    { disas_rotate16_im, rcg_shift },
    { disas_rotate_im, rcg_shift },
    { disas_rotate8_reg, rcg_shift },
    { disas_rotate16_reg, rcg_shift },
    { disas_rotate_reg, rcg_shift },
    { disas_bitop_reg, rcg_bitop_reg },
    { disas_bitop_im, rcg_bitop_im },
    { disas_branch, rcg_branch },
    { disas_dbcc, rcg_dbcc },
    { disas_scc, rcg_scc },
    { disas_pea, rcg_pea },
    { disas_jump, rcg_jump },
    { disas_rts, rcg_rts },
    { disas_link, rcg_link },
    { disas_linkl, rcg_link },
    { disas_unlk, rcg_unlk },
    { disas_movem, rcg_movem },
};

/*
 * For each opcode, its place in rcg_procs. All are 0 for ColdFire CPUs: the
 * functions here know nothing of what is different in them.
 */
static uint8_t rcg_table[65536];

static void rcg_register_insns(CPUM68KState *env)
{
    disas_proc last = NULL;
    int n = 0;

    if (!tcg_rcg_active()) {
        return;
    }
    tcg_lookup_key.own[0].gadget = rcg_gadgets[RCG_G_LOOK_UP_PC].gadget;
    if (!m68k_feature(env, M68K_FEATURE_M68K)) {
        return;
    }
    QEMU_BUILD_BUG_ON(ARRAY_SIZE(rcg_procs) > 256);
    for (int i = 0; i < ARRAY_SIZE(rcg_table); i++) {
        if (opcode_table[i] != last) {
            last = opcode_table[i];
            n = ARRAY_SIZE(rcg_procs) - 1;
            while (n && rcg_procs[n].disas != last) {
                n--;
            }
        }
        rcg_table[i] = n;
    }
}

/* Emits a gadget for the instruction. Returns whether there is one. */
static bool rcg_insn(CPUM68KState *env, DisasContext *s, uint16_t insn)
{
    target_ulong pc = s->pc;

    if (!rcg_usable(s->base.plugin_enabled)) {
        return false;
    }
    if (rcg_table[insn] && rcg_procs[rcg_table[insn]].rcg(env, s, insn)) {
        return true;
    }
    s->pc = pc;
    trace_rcg_insn_declined(s->base.pc_next, (void *)(uintptr_t)insn);
    return false;
}

#else

static bool rcg_update_cc_op(DisasContext *s)
{
    return false;
}

static void rcg_register_insns(CPUM68KState *env)
{
}

static bool rcg_insn(CPUM68KState *env, DisasContext *s, uint16_t insn)
{
    return false;
}

#endif
