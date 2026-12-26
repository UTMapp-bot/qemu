/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * RCG's half for RV64 guests: from an instruction that a trans_*() function
 * has decoded and checked to one gadget that does all of it. rcg-gen.py lists
 * the gadgets, and docs/devel/tcg-rcg.rst describes RCG.
 *
 * Each function here returns whether it emitted a gadget. If it did not, the
 * instruction is TCG's, and nothing has been emitted.
 */

#if defined(TARGET_RISCV64) && defined(TCG_HAVE_RCG)
#include "tcg/rcg-insn.h"
#include "tcg/lookup-key.h"
#include "tcg/rcg-table.c.inc"

/* The gadgets are for a CPU that runs in 64-bit mode. */
static bool rcg_ok(DisasContext *ctx)
{
    return rcg_usable(ctx->base.plugin_enabled) &&
           get_xl(ctx) == MXL_RV64 && get_xl_max(ctx) == MXL_RV64;
}

/* The global for an x register, or NULL for x0 */
static TCGTemp *rcg_gpr_temp(int reg)
{
    return reg ? tcgv_tl_temp(cpu_gpr[reg]) : NULL;
}

static void rcg_gpr_in(RCGInsn *r, unsigned word, int reg)
{
    if (reg) {
        rcg_word_in(r, word, tcgv_tl_temp(cpu_gpr[reg]));
    } else {
        rcg_word(r, word, RCG_ZERO_OFS);
    }
}

static void rcg_gpr_out(RCGInsn *r, unsigned word, int reg)
{
    if (reg) {
        rcg_word_out(r, word, tcgv_tl_temp(cpu_gpr[reg]));
    } else {
        rcg_word(r, word, RCG_SINK_OFS);
    }
}

/*
 * The neighbors that one gadget does together: of any operands, and two LDs or
 * SDs of which the second is at the next 8 bytes, or at those before
 */
static GHashTable *rcg_any_pairs, *rcg_up_pairs, *rcg_down_pairs;

static void rcg_init(void)
{
    rcg_any_pairs = rcg_pairs_init(rcg_pairs, ARRAY_SIZE(rcg_pairs));
    rcg_up_pairs = rcg_pairs_init(rcg_pairs_up, ARRAY_SIZE(rcg_pairs_up));
    rcg_down_pairs = rcg_pairs_init(rcg_pairs_down, ARRAY_SIZE(rcg_pairs_down));
}

/*
 * Emits the gadget @g for @r, or one of @pairs for it and the one before it.
 * rcg_mem() has seen to the memory order, and otherwise the guest's is weak.
 */
static void rcg_emit_pair(DisasContext *ctx, GHashTable *pairs, int g,
                          const RCGInsn *r)
{
    if (r->raises || (rcg_gadgets[g].access & RCG_PURE)) {
        rcg_gen_ordered(&rcg_gadgets[g], r, ctx->base.pc_next);
    } else {
        rcg_gen_pair(pairs, ctx->base.insn_start, &rcg_gadgets[g], r,
                     ctx->base.pc_next);
    }
    ctx->rcg_done = true;
}

static void rcg_emit(DisasContext *ctx, int g, const RCGInsn *r)
{
    rcg_emit_pair(ctx, rcg_any_pairs, g, r);
}

/* Sets rd to @val, or if that is @pcrel, to where it is from the pc. */
static void rcg_emit_li(DisasContext *ctx, int rd, target_long val, bool pcrel)
{
    RCGInsn r = { };

    rcg_gpr_out(&r, RCG_W_D, rd);
    if (pcrel) {
        rcg_in(&r, tcgv_tl_temp(cpu_pc));
        rcg_word(&r, RCG_W_IMM, val - ctx->pc_save);
    } else {
        rcg_word(&r, RCG_W_IMM, val);
    }
    rcg_emit(ctx, pcrel ? RCG_G_AUIPC : RCG_G_LI, &r);

    /* Remember it for an ADDI right after it. */
    ctx->rcg_li.rd = rd;
    ctx->rcg_li.pcrel = pcrel;
    ctx->rcg_li.val = val;
    ctx->rcg_li.end = ctx->base.pc_next + ctx->cur_insn_len;
}

/* Whether the instruction before this one set @reg to ctx->rcg_li.val. */
static bool rcg_li_known(DisasContext *ctx, int reg)
{
    return reg && ctx->rcg_li.rd == reg &&
           ctx->rcg_li.end == ctx->base.pc_next;
}

/* Sets rd to a constant that is known here, or one that is @pcrel. */
static bool rcg_li(DisasContext *ctx, int rd, target_long val, bool pcrel)
{
    if (!rcg_ok(ctx) || !rd ||
        (pcrel && !(tb_cflags(ctx->base.tb) & CF_PCREL))) {
        return false;
    }
    rcg_emit_li(ctx, rd, val, pcrel);
    return true;
}

/* The gadget @g for rd = rs1 op rs2, or rs1 op imm. */
static bool rcg_alu(DisasContext *ctx, int g, int rd, int rs1, int rs2,
                    target_long imm)
{
    RCGInsn r = { };

    if (!rcg_ok(ctx) || !rd) {
        return false;
    }
    if (g == RCG_G_ADDI || g == RCG_G_ADDIW) {
        bool addi = g == RCG_G_ADDI;

        if (!rs1) {
            rcg_emit_li(ctx, rd, imm, false);
            return true;
        }
        /*
         * The second half of a constant, whose first half is then most often
         * dead, and dropped.
         */
        if (rcg_li_known(ctx, rs1) && (addi || !ctx->rcg_li.pcrel)) {
            imm += ctx->rcg_li.val;
            rcg_emit_li(ctx, rd, addi ? imm : (int32_t)imm, ctx->rcg_li.pcrel);
            return true;
        }
        if (!imm) {
            g = addi ? RCG_G_MV : RCG_G_SEXT_W;
        }
    } else if (g == RCG_G_ANDI && imm == 0xff) {
        g = RCG_G_ZEXT_B;
    }
    rcg_gpr_out(&r, RCG_W_D, rd);
    rcg_gpr_in(&r, RCG_W_S1, rs1);
    rcg_gpr_in(&r, RCG_W_S2, rs2);
    rcg_word(&r, RCG_W_IMM, imm);
    rcg_emit(ctx, g, &r);
    return true;
}

static bool rcg_rr(DisasContext *ctx, int g, arg_r *a)
{
    return rcg_alu(ctx, g, a->rd, a->rs1, a->rs2, 0);
}

static bool rcg_ri(DisasContext *ctx, int g, arg_i *a)
{
    return rcg_alu(ctx, g, a->rd, a->rs1, 0, a->imm);
}

static bool rcg_rx(DisasContext *ctx, int g, arg_r2 *a)
{
    return rcg_alu(ctx, g, a->rd, a->rs1, 0, 0);
}

/* A shift by an immediate below @len */
static bool rcg_shift(DisasContext *ctx, int g, arg_shift *a, int len)
{
    return a->shamt < len && rcg_alu(ctx, g, a->rd, a->rs1, 0, a->shamt);
}

/* BSETI, BCLRI and BINVI, which are ORI, ANDI and XORI of a wider immediate */
static bool rcg_bit(DisasContext *ctx, int g, arg_shift *a)
{
    target_long bit = 1ull << (a->shamt & 63);

    return a->shamt < 64 && rcg_alu(ctx, g, a->rd, a->rs1, 0,
                                    g == RCG_G_ANDI ? ~bit : bit);
}

/*
 * Whether loads and stores are to be the ordered gadgets, each of which comes
 * after the plain one in rcg_gadgets[]: Ztso is an order that LDAPR and STLR
 * give, if the host has them. They are in order with TCG's accesses too, which
 * have a barrier after a load and before a store.
 *
 * This asks what tcg_gen_rich_mo() would do for a guest that always has that
 * order. The TB's guest_mo stays as it is, or TCG would add barriers to those.
 */
static bool rcg_tso(DisasContext *ctx)
{
    TCGBar guest_mo = tcg_ctx->guest_mo;
    bool ordered;

    if (!ctx->ztso) {
        return false;
    }
    tcg_ctx->guest_mo = TCG_MO_ALL & ~TCG_MO_ST_LD;
    ordered = tcg_gen_rich_mo(0);
    tcg_ctx->guest_mo = guest_mo;
    return ordered;
}

/*
 * A load to the global @dest, or a store of @src, or for x0 of NULL. @g is
 * the gadget that does not check the alignment. This also keeps the order that
 * Ztso asks for.
 */
static bool rcg_mem(DisasContext *ctx, int g, TCGTemp *dest, TCGTemp *src,
                    int rs1, target_long imm, MemOp memop)
{
    bool is_load = rcg_gadgets[g].access & RCG_LOAD;
    static const uint16_t align_ops[RCG_G_SD + 1] = {
        [RCG_G_LH] = RCG_G_LH_ALIGN, [RCG_G_LHU] = RCG_G_LHU_ALIGN,
        [RCG_G_LW] = RCG_G_LW_ALIGN, [RCG_G_LWU] = RCG_G_LWU_ALIGN,
        [RCG_G_LD] = RCG_G_LD_ALIGN, [RCG_G_FLW] = RCG_G_FLW_ALIGN,
        [RCG_G_SH] = RCG_G_SH_ALIGN, [RCG_G_SW] = RCG_G_SW_ALIGN,
        [RCG_G_SD] = RCG_G_SD_ALIGN,
    };
    RCGInsn r = { };
    GHashTable *pairs = rcg_any_pairs;
    bool align, ordered;

    /* Pointer masking, and big-endian data, are TCG's. */
    if (!rcg_ok(ctx) || ctx->addr_xl != 64 || (memop & MO_BSWAP) != MO_LE ||
        !tcg_rich_access(memop, &align)) {
        return false;
    }
    if (align) {
        g = align_ops[g];
    }
    if (is_load) {
        if (dest) {
            rcg_word_out(&r, RCG_W_D, dest);
        } else {
            rcg_word(&r, RCG_W_D, RCG_SINK_OFS);
        }
    } else if (src) {
        rcg_word_in(&r, RCG_W_S2, src);
    } else {
        rcg_word(&r, RCG_W_S2, RCG_ZERO_OFS);
    }
    rcg_gpr_in(&r, RCG_W_S1, rs1);
    rcg_word(&r, RCG_W_OFS, imm);
    rcg_word_mem(&r, memop, ctx->mem_idx);

    ordered = !align && rcg_tso(ctx);
    if (ctx->ztso && !ordered && !is_load) {
        tcg_gen_mb(TCG_MO_LD_ST | TCG_MO_ST_ST | TCG_BAR_STRL);
    }
    g += ordered;

    /*
     * One LDP or STP can do both of two LDs or SDs next to each other. But
     * Zama16b makes misaligned accesses atomic that are not in one. The
     * ordered gadgets are for aligned addresses.
     */
    if (ctx->rcg_mem.end == ctx->base.pc_next && ctx->rcg_mem.g == g &&
        ctx->rcg_mem.rs1 == rs1 && !ctx->rcg_mem.base_changed &&
        (memop & MO_SIZE) == MO_64 &&
        (ordered || (memop & MO_ATOM_MASK) != MO_ATOM_WITHIN16)) {
        if (imm == ctx->rcg_mem.imm + 8) {
            pairs = rcg_up_pairs;
        } else if (imm == ctx->rcg_mem.imm - 8) {
            pairs = rcg_down_pairs;
        }
    }
    ctx->rcg_mem.g = g;
    ctx->rcg_mem.rs1 = rs1;
    ctx->rcg_mem.imm = imm;
    ctx->rcg_mem.base_changed = dest && dest == rcg_gpr_temp(rs1);
    ctx->rcg_mem.end = ctx->base.pc_next + ctx->cur_insn_len;

    rcg_emit_pair(ctx, pairs, g, &r);
    if (ctx->ztso && !ordered && is_load) {
        tcg_gen_mb(TCG_MO_LD_LD | TCG_MO_LD_ST | TCG_BAR_LDAQ);
    }
    return true;
}

static bool rcg_load(DisasContext *ctx, arg_lb *a, MemOp memop)
{
    static const uint16_t ops[MO_SSIZE + 1] = {
        [MO_SB] = RCG_G_LB, [MO_UB] = RCG_G_LBU, [MO_SW] = RCG_G_LH,
        [MO_UW] = RCG_G_LHU, [MO_SL] = RCG_G_LW, [MO_UL] = RCG_G_LWU,
        [MO_SQ] = RCG_G_LD, [MO_UQ] = RCG_G_LD,
    };

    return (memop & MO_SIZE) <= MO_64 &&
           rcg_mem(ctx, ops[memop & MO_SSIZE], rcg_gpr_temp(a->rd), NULL,
                   a->rs1, a->imm, memop);
}

static const uint16_t rcg_store_ops[] = {
    [MO_8] = RCG_G_SB, [MO_16] = RCG_G_SH, [MO_32] = RCG_G_SW,
    [MO_64] = RCG_G_SD,
};

static bool rcg_store(DisasContext *ctx, arg_sb *a, MemOp memop)
{
    return (memop & MO_SIZE) <= MO_64 &&
           rcg_mem(ctx, rcg_store_ops[memop & MO_SIZE], NULL,
                   rcg_gpr_temp(a->rs2), a->rs1, a->imm, memop);
}

/* FLW and FLD */
static bool rcg_fload(DisasContext *ctx, int rd, int rs1, target_long imm,
                      MemOp memop)
{
    return rcg_mem(ctx, (memop & MO_SIZE) == MO_32 ? RCG_G_FLW : RCG_G_LD,
                   tcgv_i64_temp(cpu_fpr[rd]), NULL, rs1, imm, memop);
}

/* FSW and FSD */
static bool rcg_fstore(DisasContext *ctx, int rs2, int rs1, target_long imm,
                       MemOp memop)
{
    return rcg_mem(ctx, rcg_store_ops[memop & MO_SIZE], NULL,
                   tcgv_i64_temp(cpu_fpr[rs2]), rs1, imm, memop);
}

/* A branch to @l if @cond holds */
static bool rcg_branch(DisasContext *ctx, TCGCond cond, int rs1, int rs2,
                       TCGLabel *l)
{
    /* Of two registers, of one with x0, and of x0 with one */
    static const uint16_t ops[][3] = {
        [TCG_COND_EQ] = { RCG_G_BEQ, RCG_G_BEQZ, RCG_G_BEQZ },
        [TCG_COND_NE] = { RCG_G_BNE, RCG_G_BNEZ, RCG_G_BNEZ },
        [TCG_COND_LT] = { RCG_G_BLT, RCG_G_BLTZ, RCG_G_BGTZ },
        [TCG_COND_GE] = { RCG_G_BGE, RCG_G_BGEZ, RCG_G_BLEZ },
        [TCG_COND_LTU] = { RCG_G_BLTU, RCG_G_BLTU, RCG_G_BNEZ },
        [TCG_COND_GEU] = { RCG_G_BGEU, RCG_G_BGEU, RCG_G_BEQZ },
    };
    RCGInsn r = { };
    int form = !rs2 ? 1 : !rs1 ? 2 : 0;
    int g = ops[cond][form];
    TCGOp *prev;

    if (!rcg_ok(ctx)) {
        return false;
    }
    ctx->rcg_done = true;
    if (form == 2) {
        rs1 = rs2;
        rs2 = 0;
    }

    prev = rcg_prev_op(ctx->base.insn_start);
    for (int i = 0; prev && i < ARRAY_SIZE(rcg_branch_pairs); i++) {
        if (rcg_branch_pairs[i].branch == g &&
            rcg_branch_pairs[i].first == tcg_rich_gadget(prev)) {
            rcg_gpr_in(&r, RCG_W_N1, rs1);
            rcg_gpr_in(&r, RCG_W_N2, rs2);
            rcg_gen_br_join(prev, rcg_branch_pairs[i].both, &r, l,
                            RCG_JUMPS_START, ctx->base.pc_next);
            return true;
        }
    }

    rcg_gpr_in(&r, RCG_W_S1, rs1);
    rcg_gpr_in(&r, RCG_W_S2, rs2);
    rcg_gen_br(&rcg_gadgets[g], &r, l, RCG_JUMPS_START, ctx->base.pc_next);
    return true;
}

/*
 * Whether a jump from here can look up the next TB with rcg_emit_lookup(),
 * which knows all of the CPU's state but the pc. That is the state of this TB,
 * as after a goto_tb, but for what the translator has noted to have changed
 * since. After an instruction that may change more, it does not hold. The one
 * thing that can have changed besides is that a comparison or a conversion to
 * integer has set mstatus.FS to Dirty; the next TB may do that again.
 */
static bool rcg_can_lookup(DisasContext *ctx)
{
    uint32_t cflags = tb_cflags(ctx->base.tb);

    /*
     * Without CF_PCREL, the pc is not always up to date. With CFI, the next
     * instruction's state depends on the jump. A vector instruction that set
     * a vstart to 0 that was not may have changed VL_EQ_VLMAX.
     */
    return rcg_ok(ctx) && !(cflags & CF_NO_GOTO_PTR) && (cflags & CF_PCREL) &&
           !ctx->itrigger && !ctx->sdext_step && !ctx->fcfi_enabled &&
           ctx->vstart_eq_zero ==
           FIELD_EX32(ctx->base.tb->flags, TB_FLAGS, VSTART_EQ_ZERO);
}

/* Goes on with the TB at the pc, or with @jalr at rs1 + imm. */
static void rcg_emit_lookup(DisasContext *ctx, bool jalr, int rs1,
                            target_long imm)
{
    uint32_t flags = ctx->base.tb->flags;
    RCGInsn r = { .raises = true };

    flags = FIELD_DP32(flags, TB_FLAGS, FS, ctx->mstatus_fs);
    flags = FIELD_DP32(flags, TB_FLAGS, VS, ctx->mstatus_vs);

    if (jalr) {
        rcg_gpr_in(&r, RCG_W_S1, rs1);
        rcg_word(&r, RCG_W_IMM, imm);
        rcg_out(&r, tcgv_tl_temp(cpu_pc));
    } else {
        rcg_in(&r, tcgv_tl_temp(cpu_pc));
    }
    rcg_word(&r, RCG_W_FLAGS, flags);
    rcg_word(&r, RCG_W_CS_BASE, ctx->base.tb->cs_base);
    /* rcg.py's LOOKUP_WORDS; the last is for the gadget to write. */
    rcg_word(&r, RCG_W_HELPER, (uintptr_t)helper_lookup_tb_ptr);
    rcg_word(&r, RCG_W_LOGLEVEL, (uintptr_t)tcg_lookup_key.loglevel);
    rcg_word(&r, RCG_W_LOG_MASK, tcg_lookup_key.log_mask);
    rcg_word(&r, RCG_W_CODE, 0);
    rcg_emit(ctx, jalr ? RCG_G_JR : RCG_G_LOOKUP, &r);
    /* The gadget does not come back, but the TB has to end. */
    tcg_gen_exit_tb(NULL, 0);
}

/* Goes on at the pc: see rcg_can_lookup(). */
static bool rcg_lookup(DisasContext *ctx)
{
    if (!rcg_can_lookup(ctx)) {
        return false;
    }
    rcg_emit_lookup(ctx, false, 0, 0);
    return true;
}

/*
 * JALR for a CPU on which any even address is a valid target. This may emit a
 * goto_tb.
 */
static bool rcg_jalr(DisasContext *ctx, arg_jalr *a)
{
    /* Zicfilp keeps track of indirect jumps. */
    if (ctx->fcfi_enabled) {
        return false;
    }
    if (rcg_li_known(ctx, a->rs1) && ctx->rcg_li.pcrel) {
        /* AUIPC before it makes this a direct jump, as in most calls. */
        target_long diff = (ctx->rcg_li.val + a->imm) & -2;

        diff -= ctx->base.pc_next;
        if (a->rd) {
            rcg_emit_li(ctx, a->rd, ctx->base.pc_next + ctx->cur_insn_len,
                        true);
        }
        gen_goto_tb(ctx, 0, diff);
        return true;
    }

    /* The link would overwrite the address. */
    if (!rcg_can_lookup(ctx) || (a->rd && a->rd == a->rs1)) {
        return false;
    }
    if (a->rd) {
        rcg_emit_li(ctx, a->rd, ctx->base.pc_next + ctx->cur_insn_len, true);
    }
    rcg_emit_lookup(ctx, true, a->rs1, a->imm);
    return true;
}

/*
 * The rounding mode of a gadget that rounds. Any other that is static is
 * TCG's.
 */
#define RCG_RM(op, rm) \
    ((rm) == RISCV_FRM_DYN ? op##_DYN : (rm) == RISCV_FRM_RNE ? op##_RNE : -1)
/* That of one that is exact, but illegal if the rounding mode is not valid */
#define RCG_RM_ANY(op, rm) \
    ((rm) == RISCV_FRM_DYN ? op##_DYN : (rm) <= RISCV_FRM_RMM ? op##_ANY : -1)
/* Whether that one sets it */
#define RCG_RM_SET(rm) ((rm) == RISCV_FRM_DYN ? RISCV_FRM_DYN : -1)
/* That of one with a gadget for each */
#define RCG_RM_ALL(op, rm)              \
    ((rm) == RISCV_FRM_DYN ? op##_DYN : \
     (rm) == RISCV_FRM_RNE ? op##_RNE : \
     (rm) == RISCV_FRM_RTZ ? op##_RTZ : \
     (rm) == RISCV_FRM_RDN ? op##_RDN : \
     (rm) == RISCV_FRM_RUP ? op##_RUP : \
     (rm) == RISCV_FRM_RMM ? op##_RMM : -1)

/*
 * The floating-point gadget @g, or none if it is negative. dest and the
 * sources that it has are the globals of registers, of either file; NULL for
 * a source is x0. The gadget may set the rounding mode @rm, or none if it is
 * negative.
 */
static bool rcg_fp(DisasContext *ctx, int g, int rm, TCGTemp *dest,
                   TCGTemp *src1, TCGTemp *src2, TCGTemp *src3)
{
    const struct {
        unsigned word;
        TCGTemp *ts;
    } srcs[] = {
        { RCG_W_S1, src1 }, { RCG_W_S2, src2 }, { RCG_W_S3, src3 },
    };
    RCGInsn r = { .raises = rm >= 0 };

    /* With Zfinx, the registers and the boxes are others. */
    if (g < 0 || !rcg_ok(ctx) || ctx->cfg_ptr->ext_zfinx) {
        return false;
    }
    if (rm >= 0) {
        /* For the illegal instruction exception of a reserved frm */
        decode_save_opc(ctx, 0);
        if (ctx->frm != rm) {
            ctx->frm = -1;
        }
    }
    if (dest) {
        rcg_word_out(&r, RCG_W_D, dest);
    } else {
        rcg_word(&r, RCG_W_D, RCG_SINK_OFS);
    }
    for (int i = 0; i < ARRAY_SIZE(srcs); i++) {
        if (srcs[i].ts) {
            rcg_word_in(&r, srcs[i].word, srcs[i].ts);
        } else {
            rcg_word(&r, srcs[i].word, RCG_ZERO_OFS);
        }
    }
    rcg_emit(ctx, g, &r);
    return true;
}

#define FPR(reg) tcgv_i64_temp(cpu_fpr[reg])

/* rd = op(rs1, rs2, rs3), all of them f registers */
static bool rcg_f3(DisasContext *ctx, int g, int rm, int rd, int rs1, int rs2,
                   int rs3)
{
    if (!rcg_fp(ctx, g, rm, FPR(rd), FPR(rs1), FPR(rs2), FPR(rs3))) {
        return false;
    }
    mark_fs_dirty(ctx);
    return true;
}

static bool rcg_f2(DisasContext *ctx, int g, int rm, int rd, int rs1, int rs2)
{
    return rcg_f3(ctx, g, rm, rd, rs1, rs2, rs2);
}

static bool rcg_f1(DisasContext *ctx, int g, int rm, int rd, int rs1)
{
    return rcg_f3(ctx, g, rm, rd, rs1, rs1, rs1);
}

/* An f register from an x register */
static bool rcg_f_x(DisasContext *ctx, int g, int rm, int rd, int rs1)
{
    if (!rcg_fp(ctx, g, rm, FPR(rd), rcg_gpr_temp(rs1), NULL, NULL)) {
        return false;
    }
    mark_fs_dirty(ctx);
    return true;
}

/* An x register from one or two f registers */
static bool rcg_x_f(DisasContext *ctx, int g, int rm, int rd, int rs1, int rs2)
{
    return rcg_fp(ctx, g, rm, rcg_gpr_temp(rd), FPR(rs1), FPR(rs2), NULL);
}

/*
 * FSGNJ and its kin: @g for two registers, or if they are the same @one, with
 * the immediate @imm if it takes one.
 */
static bool rcg_fsgnj(DisasContext *ctx, int g, int one, target_long imm,
                      arg_r *a)
{
    RCGInsn r = { };
    bool same = a->rs1 == a->rs2;

    if (!rcg_ok(ctx) || ctx->cfg_ptr->ext_zfinx) {
        return false;
    }
    rcg_word_out(&r, RCG_W_D, FPR(a->rd));
    rcg_word_in(&r, RCG_W_S1, FPR(a->rs1));
    rcg_word_in(&r, RCG_W_S2, FPR(a->rs2));
    rcg_word(&r, RCG_W_IMM, imm);
    rcg_emit(ctx, same ? one : g, &r);
    mark_fs_dirty(ctx);
    return true;
}
#undef FPR

/* Traces the instructions that have no gadget, by their opcode. */
static void rcg_trace_declined(DisasContext *ctx)
{
    if (rcg_ok(ctx) && !ctx->rcg_done) {
        trace_rcg_insn_declined(ctx->base.pc_next,
                                (void *)(uintptr_t)ctx->opcode);
    }
    ctx->rcg_done = false;
}

#else
/* The arguments are not looked at, so the names of gadgets need not exist. */
static void rcg_init(void)
{
}

static bool rcg_lookup(DisasContext *ctx)
{
    return false;
}

static bool rcg_li(DisasContext *ctx, int rd, target_long val, bool pcrel)
{
    return false;
}

static void rcg_trace_declined(DisasContext *ctx)
{
}

#define rcg_rr(...) false
#define rcg_ri(...) false
#define rcg_rx(...) false
#define rcg_shift(...) false
#define rcg_bit(...) false
#define rcg_load(...) false
#define rcg_store(...) false
#define rcg_fload(...) false
#define rcg_fstore(...) false
#define rcg_branch(...) false
#define rcg_jalr(...) false
#define rcg_f3(...) false
#define rcg_f2(...) false
#define rcg_f1(...) false
#define rcg_f_x(...) false
#define rcg_x_f(...) false
#define rcg_fsgnj(...) false
#endif
