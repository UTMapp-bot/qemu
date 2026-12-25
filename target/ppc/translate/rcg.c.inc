/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * RCG for PowerPC: under TCTI, an instruction that rcg-gen.py has a gadget for
 * becomes one rich op in place of its TCG ops. See docs/devel/tcg-rcg.rst.
 *
 * The functions that emit an instruction's TCG ops call these after all their
 * checks, with the gadget's name in RCG(). They return whether they emitted
 * it; if not, the caller goes on with TCG's ops.
 */

#if defined(TCG_HAVE_RCG) && !defined(CONFIG_USER_ONLY)

#include "tcg/rcg-insn.h"
#ifdef TARGET_PPC64
#include "rcg-table-ppc64.c.inc"
#else
#include "rcg-table-ppc.c.inc"
#endif

#define RCG(NAME) RCG_G_##NAME
/* The same for a gadget that only 64-bit guests have. */
#ifdef TARGET_PPC64
#define RCG64(NAME) RCG(NAME)
#else
#define RCG64(NAME) 0
#endif

static TCGTemp *rcg_state(int i)
{
    switch (i) {
    case RCG_STATE_SO:
        return tcgv_tl_temp(cpu_so);
    case RCG_STATE_OV:
        return tcgv_tl_temp(cpu_ov);
    case RCG_STATE_OV32:
        return tcgv_tl_temp(cpu_ov32);
    case RCG_STATE_CA:
        return tcgv_tl_temp(cpu_ca);
    case RCG_STATE_CA32:
        return tcgv_tl_temp(cpu_ca32);
    case RCG_STATE_CTR:
        return tcgv_tl_temp(cpu_ctr);
    case RCG_STATE_LR:
        return tcgv_tl_temp(cpu_lr);
    case RCG_STATE_NIP:
        return tcgv_tl_temp(cpu_nip);
    case RCG_STATE_XER:
        return tcgv_tl_temp(cpu_xer);
#ifdef TARGET_PPC64
    case RCG_STATE_CFAR:
        return tcgv_tl_temp(cpu_cfar);
#endif
    case RCG_STATE_FPSCR:
        return tcgv_tl_temp(cpu_fpscr);
    case RCG_STATE_ACCESS_TYPE:
        return tcgv_i32_temp(cpu_access_type);
    case RCG_STATE_CRF0 ... RCG_STATE_CRF7:
        return tcgv_i32_temp(cpu_crf[i - RCG_STATE_CRF0]);
    default:
        g_assert_not_reached();
    }
}

/* Tells the back end of the gadgets that look up a TB. */
static void rcg_init_lookup(void)
{
    static const struct {
        int after, gadget;
    } own[] = {
        { RCG(TO_LR), RCG(LOOK_UP_LR) },
        { RCG(TO_CTR), RCG(LOOK_UP_CTR) },
#ifdef TARGET_PPC64
        { RCG(TO_LR) + 1, RCG(LOOK_UP_LR) + 1 },
        { RCG(TO_CTR) + 1, RCG(LOOK_UP_CTR) + 1 },
#endif
    };

    QEMU_BUILD_BUG_ON(ARRAY_SIZE(own) + 1 > TCG_LOOKUP_NB_OWN);
    if (!tcg_rcg_active()) {
        return;
    }
    tcg_lookup_key.own[0].gadget = rcg_gadgets[RCG(LOOK_UP_NIP)].gadget;
    for (int i = 0; i < ARRAY_SIZE(own); i++) {
        tcg_lookup_key.own[i + 1].after = rcg_gadgets[own[i].after].gadget;
        tcg_lookup_key.own[i + 1].gadget = rcg_gadgets[own[i].gadget].gadget;
    }
}

static bool rcg_ok(DisasContext *ctx)
{
    return rcg_usable(ctx->base.plugin_enabled);
}

/*
 * The gadget to use for @g, the plain one of an instruction: with OE and Rc if
 * they are set, and for the mode of the CPU.
 */
static int rcg_form(DisasContext *ctx, int g, bool oe, bool rc)
{
    g += oe ? rcg_info[g].oe : 0;
    g += rc ? rcg_info[g].rc : 0;
    return g + (NARROW_MODE(ctx) ? rcg_info[g].narrow : 0);
}

/* Names the globals that the gadget reaches by itself. */
static void rcg_implicit(RCGInsn *r, int g)
{
    for (uint32_t m = rcg_info[g].in; m; m &= m - 1) {
        rcg_in(r, rcg_state(ctz32(m)));
    }
    for (uint32_t m = rcg_info[g].out; m; m &= m - 1) {
        rcg_out(r, rcg_state(ctz32(m)));
    }
}

static void rcg_put(DisasContext *ctx, int g, RCGInsn *r)
{
    rcg_implicit(r, g);
    rcg_gen(&rcg_gadgets[g], r, ctx->cia);
}

/* Sets the word @name to a register that the gadget reads. */
static void rcg_src(RCGInsn *r, unsigned name, int reg)
{
    rcg_word_in(r, name, tcgv_tl_temp(cpu_gpr[reg]));
}

/* The same for the base of an address, for which r0 is 0. */
static void rcg_base(RCGInsn *r, int reg)
{
    if (reg) {
        rcg_src(r, RCG_W_S1, reg);
    } else {
        rcg_word(r, RCG_W_S1, RCG_ZERO_OFS);
    }
}

/* Sets the word @name to a register or CR field that the gadget @g writes. */
static void rcg_dest(RCGInsn *r, int g, unsigned name, TCGTemp *ts)
{
    rcg_word_out(r, name, ts);
    if (rcg_info[g].reads_dest) {
        rcg_in(r, ts);
    }
}

/* rt = ra op rb, or ra op imm if rb is -1; ra is -1 if there is none. */
static bool rcg_alu(DisasContext *ctx, int g, bool oe, bool rc,
                    int rt, int ra, int rb, target_long imm)
{
    RCGInsn r = { };

    if (!rcg_ok(ctx)) {
        return false;
    }
    g = rcg_form(ctx, g, oe, rc);
    rcg_dest(&r, g, RCG_W_D, tcgv_tl_temp(cpu_gpr[rt]));
    if (ra >= 0) {
        rcg_src(&r, RCG_W_S1, ra);
    }
    if (rb >= 0) {
        rcg_src(&r, RCG_W_S2, rb);
    }
    rcg_word(&r, RCG_W_IMM, imm);
    rcg_put(ctx, g, &r);
    return true;
}

/*
 * A rotation of rs by sh to the left, or by rb if it is not -1, of which mask
 * goes to ra. bits is the size of what is rotated.
 */
static bool rcg_rotate(DisasContext *ctx, int g, bool rc, int ra, int rs,
                       int rb, int sh, int bits, target_ulong mask)
{
    RCGInsn r = { };

    if (!rcg_ok(ctx)) {
        return false;
    }
    g = rcg_form(ctx, g, false, rc);
    rcg_dest(&r, g, RCG_W_D, tcgv_tl_temp(cpu_gpr[ra]));
    rcg_src(&r, RCG_W_S1, rs);
    if (rb >= 0) {
        rcg_src(&r, RCG_W_S2, rb);
    }
    rcg_word(&r, RCG_W_SH, -sh & (bits - 1));
    rcg_word(&r, RCG_W_MASK, mask);
    rcg_put(ctx, g, &r);
    return true;
}

/* A move between a register and something that is not a GPR: @ofs is its place
 * in env if it is no global, else @ts is. */
static bool rcg_move(DisasContext *ctx, int gpr, TCGTemp *ts, intptr_t ofs,
                     bool to_gpr)
{
    RCGInsn r = { };
    TCGTemp *reg = tcgv_tl_temp(cpu_gpr[gpr]);

    if (!rcg_ok(ctx)) {
        return false;
    }
    if (to_gpr) {
        rcg_word_out(&r, RCG_W_D, reg);
        if (ts) {
            rcg_word_in(&r, RCG_W_S1, ts);
        } else {
            rcg_word(&r, RCG_W_S1, ofs);
        }
    } else {
        rcg_word_in(&r, RCG_W_S1, reg);
        if (ts) {
            rcg_word_out(&r, RCG_W_D, ts);
        } else {
            rcg_word(&r, RCG_W_D, ofs);
        }
    }
    rcg_put(ctx, RCG(MR), &r);
    return true;
}

/* The comparisons, by the operands' size, their sign and whether rb is there. */
static bool rcg_compare(DisasContext *ctx, bool is64, bool is_signed, int bf,
                        int ra, int rb, target_long imm)
{
    static const uint16_t ops[2][2][2] = {
        { { RCG(CMPLWI), RCG(CMPLW) }, { RCG(CMPWI), RCG(CMPW) } },
#ifdef TARGET_PPC64
        { { RCG(CMPLDI), RCG(CMPLD) }, { RCG(CMPDI), RCG(CMPD) } },
#endif
    };
    int g = ops[is64][is_signed][rb >= 0];
    RCGInsn r = { };

    if (!rcg_ok(ctx)) {
        return false;
    }
    ctx->rcg_compare = g;
    ctx->rcg_compare_crf = bf;
    rcg_dest(&r, g, RCG_W_CRD, tcgv_i32_temp(cpu_crf[bf]));
    rcg_src(&r, RCG_W_S1, ra);
    if (rb >= 0) {
        rcg_src(&r, RCG_W_S2, rb);
    }
    rcg_word(&r, RCG_W_IMM, imm);
    rcg_put(ctx, g, &r);
    return true;
}

/* CR bit bt = ba op bb */
static bool rcg_cr_logic(DisasContext *ctx, int g, int bt, int ba, int bb)
{
    RCGInsn r = { };

    if (!rcg_ok(ctx)) {
        return false;
    }
    rcg_dest(&r, g, RCG_W_CRD, tcgv_i32_temp(cpu_crf[bt >> 2]));
    rcg_word_in(&r, RCG_W_CRS, tcgv_i32_temp(cpu_crf[ba >> 2]));
    rcg_word_in(&r, RCG_W_CRS2, tcgv_i32_temp(cpu_crf[bb >> 2]));
    rcg_word(&r, RCG_W_SH, 3 - (bt & 3));
    rcg_word(&r, RCG_W_BIT, 3 - (ba & 3));
    rcg_word(&r, RCG_W_BIT2, 3 - (bb & 3));
    rcg_put(ctx, g, &r);
    return true;
}

/* A move from the CR field crs to crd or to a register, or from there. */
static bool rcg_move_crf(DisasContext *ctx, int g, int crd, int crs, int gpr,
                         int sh)
{
    RCGInsn r = { };

    if (!rcg_ok(ctx)) {
        return false;
    }
    if (crs >= 0) {
        rcg_word_in(&r, RCG_W_CRS, tcgv_i32_temp(cpu_crf[crs]));
    } else {
        rcg_src(&r, RCG_W_S1, gpr);
    }
    if (crd >= 0) {
        rcg_word_out(&r, RCG_W_CRD, tcgv_i32_temp(cpu_crf[crd]));
    } else {
        rcg_word_out(&r, RCG_W_D, tcgv_tl_temp(cpu_gpr[gpr]));
    }
    rcg_word(&r, RCG_W_SH, sh);
    rcg_put(ctx, g, &r);
    return true;
}

/* A gadget whose only word is a register: rt, which it writes, or rs. */
static bool rcg_one_reg(DisasContext *ctx, int g, int rt, int rs)
{
    RCGInsn r = { };

    if (!rcg_ok(ctx)) {
        return false;
    }
    if (rt >= 0) {
        rcg_word_out(&r, RCG_W_D, tcgv_tl_temp(cpu_gpr[rt]));
    } else {
        rcg_src(&r, RCG_W_S1, rs);
    }
    rcg_put(ctx, g, &r);
    return true;
}

/* Few 32-bit CPUs have isel, and none that matters here. */
static bool rcg_isel(DisasContext *ctx, int rt, int ra, int rb, int bi)
{
    RCGInsn r = { };

    if (TARGET_LONG_BITS == 32 || !rcg_ok(ctx)) {
        return false;
    }
    rcg_word_out(&r, RCG_W_D, tcgv_tl_temp(cpu_gpr[rt]));
    rcg_base(&r, ra);
    rcg_src(&r, RCG_W_S2, rb);
    rcg_word_in(&r, RCG_W_CRS, tcgv_i32_temp(cpu_crf[bi >> 2]));
    rcg_word(&r, RCG_W_BIT, 8 >> (bi & 3));
    rcg_put(ctx, RCG64(ISEL), &r);
    return true;
}

/*
 * Emits the load or store gadget @g with the words of its address, which are
 * ra and rb or, if that is -1, disp. The caller has set those of the data.
 * @type is what gen_set_access_type() takes: the gadget stores it only if it
 * faults, so TCG's ops must not rely on theirs being there after it.
 */
static void rcg_put_access(DisasContext *ctx, int g, RCGInsn *r, int ra,
                           int rb, target_long disp, bool update, MemOp memop,
                           int type)
{
    rcg_base(r, ra);
    if (rb >= 0) {
        rcg_src(r, RCG_W_S2, rb);
    }
    rcg_word(r, RCG_W_DISP, disp);
    if (update) {
        rcg_word_out(r, RCG_W_A, tcgv_tl_temp(cpu_gpr[ra]));
    }
    rcg_word_mem(r, memop, ctx->mem_idx);
    if (ctx->access_type != type) {
        ctx->access_type = -1;
    }
    rcg_put(ctx, rcg_form(ctx, g, false, false), r);
}

/* Whether a gadget can make the access, which has not to be aligned. */
static bool rcg_access_ok(DisasContext *ctx, MemOp memop, target_long disp)
{
    bool align;

    return rcg_ok(ctx) && disp == (int32_t)disp &&
           tcg_rich_access(memop, &align) && !align;
}

/* An integer load or store. memop has the byte order of the access. */
static bool rcg_load_store(DisasContext *ctx, bool store, int rt, int ra,
                           int rb, target_long disp, bool update, MemOp memop)
{
    int g = rcg_ldst[rb >= 0][update][store][!!(memop & MO_BSWAP)]
                    [memop & MO_SSIZE];
    RCGInsn r = { };

    if (!g || !rcg_access_ok(ctx, memop, disp)) {
        return false;
    }
    if (store) {
        rcg_src(&r, RCG_W_S3, rt);
    } else {
        rcg_word_out(&r, RCG_W_D, tcgv_tl_temp(cpu_gpr[rt]));
    }
    rcg_put_access(ctx, g, &r, ra, rb, disp, update, memop, ACCESS_INT);
    return true;
}

/* The FPR's own half of its VSR. */
static int rcg_fpr(int reg)
{
    return fpr_offset(reg);
}

/* All of it, the other half of which writing an FPR clears. */
static int rcg_vsr(int reg)
{
    return vsr64_offset(reg, false);
}

/* frt = the gadget @g of fra, frb and frc, but those that are -1 */
static bool rcg_fp_move(DisasContext *ctx, int g, int frt, int fra, int frb,
                        int frc)
{
    RCGInsn r = { .raises = rcg_info[g].raises };

    if (!rcg_ok(ctx)) {
        return false;
    }
    rcg_word(&r, RCG_W_FD, rcg_vsr(frt));
    rcg_word(&r, RCG_W_S1, rcg_fpr(fra));
    if (frb >= 0) {
        rcg_word(&r, RCG_W_S2, rcg_fpr(frb));
    }
    if (frc >= 0) {
        rcg_word(&r, RCG_W_S3, rcg_fpr(frc));
    }
    rcg_put(ctx, g, &r);
    return true;
}

/* The same for an instruction that sets FPSCR. */
static bool rcg_fp(DisasContext *ctx, PPCDeferredFpOp op, int frt, int fra,
                   int frb, int frc)
{
    int g = op < ARRAY_SIZE(rcg_fp_ops) ? rcg_fp_ops[op] : 0;

    return g && rcg_fp_move(ctx, g, frt, fra, frb, frc);
}

static bool rcg_fp_compare(DisasContext *ctx, int g, int bf, int fra, int frb)
{
    RCGInsn r = { .raises = true };

    if (!rcg_ok(ctx)) {
        return false;
    }
    rcg_dest(&r, g, RCG_W_CRD, tcgv_i32_temp(cpu_crf[bf]));
    rcg_word(&r, RCG_W_S1, rcg_fpr(fra));
    rcg_word(&r, RCG_W_S2, rcg_fpr(frb));
    rcg_put(ctx, g, &r);
    return true;
}

/* As rcg_load_store() for an FPR, in the CPU's byte order. */
static bool rcg_fp_load_store(DisasContext *ctx, bool store, bool single,
                              int frt, int ra, int rb, target_long disp,
                              bool update)
{
    MemOp memop = (single ? MO_32 : MO_64) | ctx->default_tcg_memop_mask;
    int g = rcg_ldst_fp[rb >= 0][update][store][!!(memop & MO_BSWAP)][!single];
    RCGInsn r = { };

    if (!g || !rcg_access_ok(ctx, memop, disp)) {
        return false;
    }
    if (store) {
        rcg_word(&r, RCG_W_S3, rcg_fpr(frt));
    } else {
        rcg_word(&r, RCG_W_FD, rcg_vsr(frt));
    }
    rcg_put_access(ctx, g, &r, ra, rb, disp, update, memop, ACCESS_FLOAT);
    return true;
}

/* The low word of the FPR as it is */
static bool rcg_stfiwx(DisasContext *ctx, int frs, int ra, int rb)
{
    MemOp memop = MO_32 | ctx->default_tcg_memop_mask;
    int g = memop & MO_BSWAP ? RCG(STFIW_BE_X) : RCG64(STFIW_LE_X);
    RCGInsn r = { };

    if (!g || !rcg_access_ok(ctx, memop, 0)) {
        return false;
    }
    rcg_word(&r, RCG_W_S3, rcg_fpr(frs));
    rcg_put_access(ctx, g, &r, ra, rb, 0, false, memop, ACCESS_FLOAT);
    return true;
}

/*
 * An AltiVec instruction with the primary opcode 4, as the opcode in @ctx says
 * it: only the decoder must have found it valid and enabled. There are too many
 * for each of the functions that emit them to name the gadget.
 */
static bool rcg_altivec(DisasContext *ctx)
{
    static const uint64_t lanes[] = {
        0x0706050403020100ull, 0x0f0e0d0c0b0a0908ull
    };
    uint32_t insn = ctx->opcode, xo = insn & 0x7ff;
    int g = rcg_altivec_ops[xo], uim = rA(insn);
    RCGInsn r = { };

    if (opc1(insn) != 4 || !rcg_ok(ctx)) {
        return false;
    }
    rcg_word(&r, RCG_W_VD, avr_full_offset(rD(insn)));
    rcg_word(&r, RCG_W_V1, avr_full_offset(rA(insn)));
    rcg_word(&r, RCG_W_V2, avr_full_offset(rB(insn)));
    rcg_word(&r, RCG_W_V3, avr_full_offset(rC(insn)));
    if (!g) {
        if ((insn & 0x3f) == 44) {
            /* The bytes from the uimm'th of {vA, vB} on, from its high end */
            g = RCG(VSLDOI);
            for (int i = 0; i < 2; i++) {
                r.table[i] = lanes[i] + (16 - VSH(insn)) * 0x0101010101010101ull;
            }
            r.has_table = true;
        } else {
            switch (xo) {
            case 452:
                g = RCG(VSL);
                break;
            case 708:
                g = RCG(VSR);
                break;
            case 1036:
            case 1100:
                g = xo == 1036 ? RCG(VSLO) : RCG(VSRO);
                memcpy(r.table, lanes, sizeof(lanes));
                r.has_table = true;
                break;
            case 524:
                g = RCG(VSPLTB);
                rcg_word(&r, RCG_W_V2,
                         avr_full_offset(rB(insn)) + 15 - (uim & 15));
                break;
            case 588:
                g = RCG(VSPLTH);
                rcg_word(&r, RCG_W_V2,
                         avr_full_offset(rB(insn)) + 14 - (uim & 7) * 2);
                break;
            case 652:
                g = RCG(VSPLTW);
                rcg_word(&r, RCG_W_V2,
                         avr_full_offset(rB(insn)) + 12 - (uim & 3) * 4);
                break;
            case 780:
            case 844:
            case 908:
                g = RCG(VSPLTI);
                rcg_word(&r, RCG_W_IMM,
                         dup_const((xo - 780) / 64, SIMM5(insn)));
                break;
            case 778:
            case 842:
                /* The scale is 2 to minus uim. */
                g = xo == 778 ? RCG(VCFUX) : RCG(VCFSX);
                rcg_word(&r, RCG_W_IMM, (127 - uim) << 23);
                break;
            case 906:
            case 970:
                g = xo == 906 ? RCG(VCTUXS) : RCG(VCTSXS);
                rcg_word(&r, RCG_W_IMM, (127 + uim) << 23);
                break;
            default:
                return false;
            }
        }
    }
    rcg_put(ctx, g, &r);
    return true;
}

/* lvsr if @right, else lvsl */
static bool rcg_shift_control(DisasContext *ctx, bool right, int vrt, int ra,
                              int rb)
{
    /* The bytes 0 to 15 and 16 to 31, from the vector's high end on */
    uint64_t base = right ? 0x1011121314151617ull : 0x0001020304050607ull;
    RCGInsn r = { };

    if (!rcg_ok(ctx)) {
        return false;
    }
    rcg_word(&r, RCG_W_VD, avr_full_offset(vrt));
    rcg_base(&r, ra);
    rcg_src(&r, RCG_W_S2, rb);
    rcg_word(&r, RCG_W_IMM, base);
    rcg_word(&r, RCG_W_MASK, base + 0x0808080808080808ull);
    rcg_word(&r, RCG_W_SH, right ? -0x0101010101010101ll : 0x0101010101010101ll);
    rcg_put(ctx, rcg_form(ctx, RCG(LVS), false, false), &r);
    return true;
}

/* lvx and stvx: the gadgets reverse the bytes, not the access. */
static bool rcg_vector_load_store(DisasContext *ctx, bool store, int vrt,
                                  int ra, int rb)
{
    MemOp memop = MO_128 | MO_ATOM_IFALIGN_PAIR;
    int g = ctx->default_tcg_memop_mask & MO_BSWAP
            ? (store ? RCG(STVX_BE) : RCG(LVX_BE))
            : (store ? RCG64(STVX_LE) : RCG64(LVX_LE));
    RCGInsn r = { };

    if (!g || !rcg_access_ok(ctx, memop, 0)) {
        return false;
    }
    rcg_word(&r, store ? RCG_W_V3 : RCG_W_VD, avr_full_offset(vrt));
    rcg_put_access(ctx, g, &r, ra, rb, 0, false, memop, ACCESS_INT);
    return true;
}

/* LR = nip */
static bool rcg_set_lr(DisasContext *ctx, target_ulong nip)
{
    RCGInsn r = { };

    if (!rcg_ok(ctx)) {
        return false;
    }
    rcg_word_out(&r, RCG_W_D, tcgv_tl_temp(cpu_lr));
    rcg_word(&r, RCG_W_IMM, nip);
    rcg_put(ctx, RCG(LI), &r);
    return true;
}

/* nip = LR or CTR, by the gadget @g */
static bool rcg_jump_to(DisasContext *ctx, int g)
{
    RCGInsn r = { };

    if (!rcg_ok(ctx)) {
        return false;
    }
    rcg_put(ctx, rcg_form(ctx, g, false, false), &r);
    return true;
}

/*
 * The conditions of a branch: goes on if it is taken, with CFAR set if the CPU
 * has it, and to @l if not.
 */
static bool rcg_branch(DisasContext *ctx, uint32_t bo, int bi, TCGLabel *l)
{
    /* By whether the bit decides, CTR does, and bits 0x8 and 0x2 of bo. */
    static const uint16_t cr[2] = { RCG(BF), RCG(BT) };
    static const uint16_t count[2] = { RCG(BDNZ), RCG(BDZ) };
    static const uint16_t both[2][2] = {
        { RCG(BDNZF), RCG(BDZF) }, { RCG(BDNZT), RCG(BDZT) },
    };
    bool z = bo & 0x2, t = bo & 0x8;
    RCGInsn r = { };
    int g;

    if (!rcg_ok(ctx)) {
        return false;
    }
    if (bo & 0x4) {
        g = cr[t];
    } else if (bo & 0x10) {
        g = count[z];
    } else {
        g = both[t][z];
    }
#ifdef TARGET_PPC64
    if (ctx->has_bhrb && ctx->bhrb_enable) {
        return false;
    }
    if (ctx->has_cfar) {
        g += RCG(BT_CFAR) - RCG(BT);
        rcg_word(&r, RCG_W_CFAR, ctx->cia);
    }
#endif
    if ((bo & 0x4) && (bi & 3) != 3) {
        /*
         * The bit may be of the comparison just before: if that instruction
         * was one at all, it was the last one that rcg_compare() saw.
         */
        TCGOp *prev = rcg_prev_op(ctx->base.insn_start);

        if (prev && ctx->rcg_compare && ctx->rcg_compare_crf == bi >> 2 &&
            tcg_rich_gadget(prev) == rcg_gadgets[ctx->rcg_compare].gadget) {
            /* The gadgets for both follow that of the comparison. */
            int join = ctx->rcg_compare + 1 + (bi & 3) * 2 + t;

#ifdef TARGET_PPC64
            join += ctx->has_cfar ? 6 : 0;
#endif
            rcg_implicit(&r, g);
            rcg_gen_br_join(prev, &rcg_gadgets[join], &r, l, RCG_JUMPS_START,
                            ctx->cia);
            return true;
        }
    }
    g = rcg_form(ctx, g, false, false);
    if (!(bo & 0x10)) {
        rcg_word_in(&r, RCG_W_CRS, tcgv_i32_temp(cpu_crf[bi >> 2]));
        rcg_word(&r, RCG_W_BIT, 8 >> (bi & 3));
    }
    rcg_implicit(&r, g);
    rcg_gen_br(&rcg_gadgets[g], &r, l, RCG_JUMPS_START, ctx->cia);
    return true;
}

#else

static void rcg_init_lookup(void)
{
}

#define RCG(NAME) 0
#define RCG64(NAME) 0
#define rcg_alu(...) false
#define rcg_rotate(...) false
#define rcg_move(...) false
#define rcg_compare(...) false
#define rcg_cr_logic(...) false
#define rcg_move_crf(...) false
#define rcg_one_reg(...) false
#define rcg_isel(...) false
#define rcg_load_store(...) false
#define rcg_fp_move(...) false
#define rcg_fp(...) false
#define rcg_fp_compare(...) false
#define rcg_fp_load_store(...) false
#define rcg_stfiwx(...) false
#define rcg_altivec(...) false
#define rcg_shift_control(...) false
#define rcg_vector_load_store(...) false
#define rcg_set_lr(...) false
#define rcg_jump_to(...) false
#define rcg_branch(...) false

#endif
