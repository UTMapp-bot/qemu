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
 * Emits the gadget @g for @r. rcg_mem() has seen to the memory order, and
 * otherwise the guest's is weak.
 */
static void rcg_emit(DisasContext *ctx, int g, const RCGInsn *r)
{
    rcg_gen_ordered(&rcg_gadgets[g], r, ctx->base.pc_next);
    ctx->rcg_done = true;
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
        [RCG_G_LD] = RCG_G_LD_ALIGN,
        [RCG_G_SH] = RCG_G_SH_ALIGN, [RCG_G_SW] = RCG_G_SW_ALIGN,
        [RCG_G_SD] = RCG_G_SD_ALIGN,
    };
    RCGInsn r = { };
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
    rcg_emit(ctx, g + ordered, &r);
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

    if (!rcg_ok(ctx)) {
        return false;
    }
    ctx->rcg_done = true;
    if (form == 2) {
        rs1 = rs2;
        rs2 = 0;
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
#define rcg_branch(...) false
#define rcg_jalr(...) false
#endif
