/*
 * translate-fp.c
 *
 * Standard FPU translation
 */

static inline void gen_reset_fpstatus(void)
{
    gen_helper_reset_fpstatus(tcg_env);
}

static inline void gen_compute_fprf_float64(TCGv_i64 arg)
{
    gen_helper_compute_fprf_float64(tcg_env, arg);
    gen_helper_float_check_status(tcg_env);
}

#if defined(TARGET_PPC64)
static void gen_set_cr1_from_fpscr(DisasContext *ctx)
{
    TCGv_i32 tmp = tcg_temp_new_i32();
    tcg_gen_trunc_tl_i32(tmp, cpu_fpscr);
    tcg_gen_shri_i32(cpu_crf[1], tmp, 28);
}
#else
static void gen_set_cr1_from_fpscr(DisasContext *ctx)
{
    tcg_gen_shri_tl(cpu_crf[1], cpu_fpscr, 28);
}
#endif

/***                    Floating-Point on the host's FPU                   ***/

/*
 * With HFLAGS_FP_HOST the common instructions run on the host's FPU, and
 * record what they did in env->fp_deferred instead of updating FPSCR.
 *
 * The host gives the result that softfloat gives, and there is nothing to
 * tell FPSCR but FPRF and FI, for every normal result.  Any other result
 * takes a slow path after the end of the TB: NaNs, infinities and what may
 * have been tiny before rounding.  The slow paths leave the TB for the next
 * instruction, as a label within the TB would make TCG forget all it keeps in
 * registers.  If they raise an exception, they have to set NIP before.
 */

/* Twice the bits of a double, which drops the sign */
#define FP_2X_INF       (0x7ffull << 53)

/*
 * The exponents of results that need no second look: those of normal numbers,
 * but for the smallest, which may have been tiny before rounding.  A single
 * with the largest exponent may come from an overflow.
 */
#define FP_EXP_INF      0x7ff
#define FP_EXP_MIN      0x002
#define FP_EXP_MAX      0x7fe
#define FP_EXP_MIN_S    0x382
#define FP_EXP_MAX_S    0x47d

static bool can_use_host_fp(DisasContext *ctx, uint32_t hflags)
{
#ifndef CONFIG_USER_ONLY
    return !(ctx->insns_flags2 & PPC2_VSX)
        && tcg_can_emit_vec_op(INDEX_op_fp2_vec, TCG_TYPE_V64, MO_64) > 0
        && tcg_can_emit_vec_op(INDEX_op_uminv_vec, TCG_TYPE_V64, MO_64) > 0
        /* What follows cannot leave a TB early. */
        && !(hflags & ((1 << HFLAGS_SE) | (1 << HFLAGS_BE) |
                       (1 << HFLAGS_INSN_CNT)))
        && !(tb_cflags(ctx->base.tb) & CF_USE_ICOUNT);
#else
    return false;
#endif
}

/*
 * FPSCR may have changed so that HFLAGS_FP_HOST did: look up the next TB.
 * This must not be left out if the flag was set.
 */
static void gen_fpscr_written(DisasContext *ctx)
{
    bool was_set = ctx->base.tb->flags & (1 << HFLAGS_FP_HOST);

    if ((was_set || ctx->fp_host_cvt) && ctx->base.is_jmp == DISAS_NEXT) {
        ctx->base.is_jmp = DISAS_CHAIN_UPDATE;
    }
}

#ifndef CONFIG_USER_ONLY
#define FP_DEFERRED(F) offsetof(CPUPPCState, fp_deferred.F)

static TCGLabel *gen_fp_slow_path(DisasContext *ctx,
                                  void (*gen)(DisasContext *,
                                              const HostFpSlowPath *))
{
    HostFpSlowPath *sp = tcg_malloc(sizeof(*sp));

    sp->label = gen_new_label();
    sp->gen = gen;
    sp->opcode = ctx->opcode;
    sp->cia = ctx->cia;
    sp->nip = ctx->base.pc_next;
    QSIMPLEQ_INSERT_TAIL(&ctx->fp_slow_paths, sp, next);
    return sp->label;
}

/* Set FPR regno, on a CPU without VSX, where it is all of the register. */
static void set_fpr_vec(int regno, TCGv_vec src)
{
    tcg_gen_st_vec(src, tcg_env, fpr_offset(regno));
}

static TCGv_vec get_fpr_vec(int regno)
{
    TCGv_vec t = tcg_temp_new_vec(TCG_TYPE_V64);

    tcg_gen_ld_vec(t, tcg_env, fpr_offset(regno));
    return t;
}

static TCGv_i64 host_fp_bits(TCGv_vec src)
{
    TCGv_i64 t = tcg_temp_new_i64();

    tcg_gen_uminv_vec(MO_64, t, src);
    return t;
}

/* The operands are in fp_deferred. */
static void gen_defer_fpscr(PPCDeferredFpOp op)
{
    tcg_gen_st_i32(tcg_constant_i32(HOST_BIG_ENDIAN ? op << 24 : op),
                   tcg_env, FP_DEFERRED(word));
}

/* Go to the slow path unless the exponent is one from min to max. */
static void gen_fp_check_exponent(TCGv_i64 bits, int min, int max,
                                  TCGLabel *slow)
{
    TCGv_i64 t = tcg_temp_new_i64();

    tcg_gen_extract_i64(t, bits, 52, 11);
    tcg_gen_subi_i64(t, t, min);
    tcg_gen_brcondi_i64(TCG_COND_GTU, t, max - min, slow);
}

/*
 * Round a double, which is itself rounded, to single, and return it as a
 * double.  Rounding twice gives what rounding once gives, except when the
 * first rounding ends half way between two singles: only the slow path knows
 * on which side of it the exact value was.
 */
static TCGv_vec gen_fp_round_single(TCGv_vec src, TCGLabel *slow)
{
    TCGv_vec r = tcg_temp_new_vec(TCG_TYPE_V64);
    TCGv_i64 bits = host_fp_bits(src);
    TCGv_i64 t = tcg_temp_new_i64();

    gen_fp_check_exponent(bits, FP_EXP_MIN_S, FP_EXP_MAX_S, slow);
    tcg_gen_shli_i64(t, bits, 64 - 29);
    tcg_gen_brcondi_i64(TCG_COND_EQ, t, INT64_MIN, slow);
    tcg_gen_fp1_vec(TCG_FP_F64_TO_F32, MO_64, r, src);
    tcg_gen_fp1_vec(TCG_FP_F32_TO_F64, MO_64, r, r);
    return r;
}

static void gen_fp_host_slow(DisasContext *ctx, const HostFpSlowPath *sp)
{
    uint32_t opcode = sp->opcode;
    TCGv_i64 t = tcg_temp_new_i64();

    gen_helper_fp_host_slow(t, tcg_env);
    set_fpr(rD(opcode), t);
    if (Rc(opcode)) {
        gen_set_cr1_from_fpscr(ctx);
    }
}

static TCGv_vec fp_one_vec(void)
{
    return tcg_constant_vec(TCG_TYPE_V64, MO_64, 0x3ffull << 52);
}

/* frt = a op b, or a * b + c */
static void gen_fp_host(DisasContext *ctx, PPCDeferredFpOp op,
                        int frt, int fra, int frb, int frc)
{
    TCGLabel *slow = gen_fp_slow_path(ctx, gen_fp_host_slow);
    bool single = op >= PPC_FP_FADDS;
    bool is_madd = false;
    TCGv_vec r = tcg_temp_new_vec(TCG_TYPE_V64);
    TCGv_vec a = get_fpr_vec(fra), b = NULL, c;

    tcg_gen_st_vec(a, tcg_env, FP_DEFERRED(a));
    if (op != PPC_FP_FRSP && op != PPC_FP_FRES) {
        b = get_fpr_vec(frb);
        tcg_gen_st_vec(b, tcg_env, FP_DEFERRED(b));
    }
    gen_defer_fpscr(op);

    switch (op) {
    case PPC_FP_FADD:
    case PPC_FP_FADDS:
        tcg_gen_fp2_vec(TCG_FP_ADD, MO_64, r, a, b);
        break;
    case PPC_FP_FSUB:
    case PPC_FP_FSUBS:
        tcg_gen_fp2_vec(TCG_FP_SUB, MO_64, r, a, b);
        break;
    case PPC_FP_FMUL:
    case PPC_FP_FMULS:
        tcg_gen_fp2_vec(TCG_FP_MUL, MO_64, r, a, b);
        break;
    case PPC_FP_FDIV:
    case PPC_FP_FDIVS:
        tcg_gen_fp2_vec(TCG_FP_DIV, MO_64, r, a, b);
        break;
    case PPC_FP_FRSP:
        r = a;
        break;
    case PPC_FP_FRES:
        tcg_gen_fp2_vec(TCG_FP_DIV, MO_64, r, fp_one_vec(), a);
        break;
    default:
        is_madd = true;
        break;
    }
    if (is_madd) {
        static const uint8_t madd_flags[4] = {
            0, TCG_FP_NEG_C, TCG_FP_NEG_RESULT,
            TCG_FP_NEG_C | TCG_FP_NEG_RESULT,
        };
        int i = op - (single ? PPC_FP_FMADDS : PPC_FP_FMADD);

        c = get_fpr_vec(frc);
        tcg_gen_st_vec(c, tcg_env, FP_DEFERRED(c));
        tcg_gen_fpmadd_vec(madd_flags[i], MO_64, r, a, b, c);
    }

    if (single) {
        r = gen_fp_round_single(r, slow);
    } else if (op == PPC_FP_FADD || op == PPC_FP_FSUB) {
        /* A tiny sum is exact, and so are zeros. */
        TCGv_i64 t = tcg_temp_new_i64();

        tcg_gen_extract_i64(t, host_fp_bits(r), 52, 11);
        tcg_gen_brcondi_i64(TCG_COND_EQ, t, FP_EXP_INF, slow);
    } else {
        gen_fp_check_exponent(host_fp_bits(r), FP_EXP_MIN, FP_EXP_MAX, slow);
    }
    set_fpr_vec(frt, r);
    if (Rc(ctx->opcode)) {
        gen_set_cr1_from_fpscr(ctx);
    }
}

/* 1 / sqrt(b), rounded twice as in the helper */
static void gen_fp_host_frsqrte(DisasContext *ctx, int frt, int frb)
{
    TCGLabel *slow = gen_fp_slow_path(ctx, gen_fp_host_slow);
    TCGv_vec r = tcg_temp_new_vec(TCG_TYPE_V64);
    TCGv_vec b = get_fpr_vec(frb);
    TCGv_i64 t = tcg_temp_new_i64();

    tcg_gen_st_vec(b, tcg_env, FP_DEFERRED(a));
    gen_defer_fpscr(PPC_FP_FRSQRTE);

    /* Any b with 0 < b < infinity gives a normal result. */
    get_fpr(t, frb);
    tcg_gen_subi_i64(t, t, 1);
    tcg_gen_brcondi_i64(TCG_COND_GEU, t, (FP_2X_INF >> 1) - 1, slow);
    tcg_gen_fp1_vec(TCG_FP_SQRT, MO_64, r, b);
    tcg_gen_fp2_vec(TCG_FP_DIV, MO_64, r, fp_one_vec(), r);
    set_fpr_vec(frt, r);
    if (Rc(ctx->opcode)) {
        gen_set_cr1_from_fpscr(ctx);
    }
}

static void gen_fp_host_slow_cmp(DisasContext *ctx, const HostFpSlowPath *sp)
{
    uint32_t opcode = sp->opcode;
    TCGv_i64 a = tcg_temp_new_i64(), b = tcg_temp_new_i64();
    TCGv_i32 crf = tcg_constant_i32(crfD(opcode));

    gen_reset_fpstatus();
    get_fpr(a, rA(opcode));
    get_fpr(b, rB(opcode));
    if (extract32(opcode, 1, 10) == 0) {
        gen_helper_FCMPU(tcg_env, a, b, crf);
    } else {
        gen_helper_FCMPO(tcg_env, a, b, crf);
    }
    gen_helper_float_check_status(tcg_env);
}

/* fcmpu and fcmpo differ for NaNs only, which take the slow path. */
static void gen_fp_host_cmp(DisasContext *ctx, int bf, int fra, int frb)
{
    TCGLabel *slow = gen_fp_slow_path(ctx, gen_fp_host_slow_cmp);
    TCGv_i64 x[2], mag[2], t = tcg_temp_new_i64();
    TCGv_i32 cc = tcg_temp_new_i32();

    for (int i = 0; i < 2; i++) {
        x[i] = tcg_temp_new_i64();
        mag[i] = tcg_temp_new_i64();
        get_fpr(x[i], i ? frb : fra);
        tcg_gen_andi_i64(mag[i], x[i], INT64_MAX);
    }
    tcg_gen_umax_i64(t, mag[0], mag[1]);
    tcg_gen_brcondi_i64(TCG_COND_GTU, t, FP_2X_INF >> 1, slow);

    /* As integers with a sign, both zeros are the same. */
    for (int i = 0; i < 2; i++) {
        tcg_gen_neg_i64(t, mag[i]);
        tcg_gen_movcond_i64(TCG_COND_LT, x[i], x[i], tcg_constant_i64(0),
                            t, mag[i]);
    }
    tcg_gen_movcond_i64(TCG_COND_LT, t, x[0], x[1],
                        tcg_constant_i64(CRF_LT), tcg_constant_i64(CRF_GT));
    tcg_gen_movcond_i64(TCG_COND_EQ, t, x[0], x[1],
                        tcg_constant_i64(CRF_EQ), t);
    tcg_gen_extrl_i64_i32(cc, t);
    tcg_gen_mov_i32(cpu_crf[bf], cc);

    /* This replaces FPCC, leaves the class bit of FPRF alone and clears FI. */
    tcg_gen_ori_i32(cc, cc, PPC_FP_VALID);
    tcg_gen_st8_i32(cc, tcg_env, FP_DEFERRED(fpcc));
    tcg_gen_st8_i32(tcg_constant_i32(PPC_FP_VALID), tcg_env, FP_DEFERRED(fi));
}

static void gen_fp_host_slow_fctiwz(DisasContext *ctx, const HostFpSlowPath *sp)
{
    uint32_t opcode = sp->opcode;
    TCGv_i64 t = tcg_temp_new_i64();

    gen_reset_fpstatus();
    get_fpr(t, rB(opcode));
    gen_helper_FCTIWZ(t, tcg_env, t);
    set_fpr(rD(opcode), t);
    gen_helper_float_check_status(tcg_env);
    if (Rc(opcode)) {
        gen_set_cr1_from_fpscr(ctx);
    }
}

static void gen_fp_host_fctiwz(DisasContext *ctx, int frt, int frb)
{
    TCGLabel *slow = gen_fp_slow_path(ctx, gen_fp_host_slow_fctiwz);
    TCGv_vec b = get_fpr_vec(frb);
    TCGv_vec r = tcg_temp_new_vec(TCG_TYPE_V64);
    TCGv_vec back = tcg_temp_new_vec(TCG_TYPE_V64);
    TCGv_i64 x = tcg_temp_new_i64(), t = tcg_temp_new_i64();
    TCGv_i32 fi = tcg_temp_new_i32();

    get_fpr(x, frb);
    tcg_gen_shli_i64(t, x, 1);
    tcg_gen_brcondi_i64(TCG_COND_GEU, t, 0x41eull << 53, slow); /* 2^31 */

    tcg_gen_fp1_vec(TCG_FP_TO_SINT, MO_64, r, b);
    tcg_gen_fp1_vec(TCG_FP_FROM_SINT, MO_64, back, r);
    set_fpr_vec(frt, r);

    /* Inexact if that is not the same number; -0 gives 0. */
    tcg_gen_xor_i64(t, x, host_fp_bits(back));
    tcg_gen_shli_i64(t, t, 1);
    tcg_gen_setcondi_i64(TCG_COND_NE, t, t, 0);
    tcg_gen_extrl_i64_i32(fi, t);
    tcg_gen_ori_i32(fi, fi, PPC_FP_VALID);
    tcg_gen_st8_i32(fi, tcg_env, FP_DEFERRED(fi));
    if (Rc(ctx->opcode)) {
        gen_set_cr1_from_fpscr(ctx);
    }
}

static void gen_fp_host_slow_lfs(DisasContext *ctx, const HostFpSlowPath *sp)
{
    TCGv_i64 t = tcg_temp_new_i64();

    gen_helper_todouble(t, sp->val);
    set_fpr(rD(sp->opcode), t);
}

/* The host makes a quiet NaN of a signaling one: leave NaNs to the helper. */
static void gen_fp_host_lfs(DisasContext *ctx, int frt, TCGv_i32 val)
{
    TCGLabel *slow = gen_fp_slow_path(ctx, gen_fp_host_slow_lfs);
    TCGv_vec r = tcg_temp_new_vec(TCG_TYPE_V64);
    TCGv_i32 t = tcg_temp_new_i32();

    QSIMPLEQ_LAST(&ctx->fp_slow_paths, HostFpSlowPath, next)->val = val;
    tcg_gen_shli_i32(t, val, 1);
    tcg_gen_brcondi_i32(TCG_COND_GTU, t, 0xff000000, slow);
    tcg_gen_dup_i32_vec(MO_32, r, val);
    tcg_gen_fp1_vec(TCG_FP_F32_TO_F64, MO_64, r, r);
    set_fpr_vec(frt, r);
}

/* This is one that stores: nothing here belongs to an instruction of the TB. */
static void gen_fp_host_slow_stfs(DisasContext *ctx, const HostFpSlowPath *sp)
{
    uint32_t opcode = sp->opcode;
    bool x_form = opc1(opcode) == 31;
    bool update = opcode & (x_form ? 32 << 1 : 1 << 26);
    MemOpIdx oi = make_memop_idx(DEF_MEMOP(MO_UL), ctx->mem_idx);
    TCGv_i64 val = tcg_temp_new_i64();
    TCGv ea = do_ea_calc(ctx, rA(opcode), x_form ? cpu_gpr[rB(opcode)] :
                         tcg_constant_tl((int16_t)opcode));

    gen_update_nip(ctx, sp->cia);
    tcg_gen_st8_i32(tcg_constant_i32(1), tcg_env,
                    offsetof(CPUState, neg.can_do_io) - sizeof(CPUState));
    get_fpr(val, rS(opcode));
    gen_helper_stfs_slow(tcg_env, ea, val, tcg_constant_i32(oi));
    if (update) {
        tcg_gen_mov_tl(cpu_gpr[rA(opcode)], ea);
    }
}

/*
 * The host rounds, and makes a quiet NaN of a signaling one, where SINGLE() in
 * the Power ISA cuts bits off: leave to the helper what is not a single.
 */
static void gen_fp_host_stfs(DisasContext *ctx, int frs, TCGv ea)
{
    TCGLabel *slow = gen_fp_slow_path(ctx, gen_fp_host_slow_stfs);
    TCGv_vec v = get_fpr_vec(frs);
    TCGv_vec s = tcg_temp_new_vec(TCG_TYPE_V64);
    TCGv_vec t = tcg_temp_new_vec(TCG_TYPE_V64);
    TCGv_i32 val = tcg_temp_new_i32();

    tcg_gen_fp1_vec(TCG_FP_F64_TO_F32, MO_64, s, v);
    tcg_gen_fp1_vec(TCG_FP_F32_TO_F64, MO_64, t, s);
    tcg_gen_fp2_vec(TCG_FP_CMP_EQ, MO_64, t, t, v);
    tcg_gen_brcondi_i64(TCG_COND_EQ, host_fp_bits(t), 0, slow);
    tcg_gen_extrl_i64_i32(val, host_fp_bits(s));
    tcg_gen_qemu_st_i32(val, ea, ctx->mem_idx, DEF_MEMOP(MO_UL));
}

static void gen_host_fp_slow_paths(DisasContext *ctx)
{
    HostFpSlowPath *sp;

    QSIMPLEQ_FOREACH(sp, &ctx->fp_slow_paths, next) {
        gen_set_label(sp->label);
        sp->gen(ctx, sp);
        gen_update_nip(ctx, sp->nip);
        tcg_gen_lookup_and_goto_ptr();
    }
}
#else
static void gen_fp_host(DisasContext *ctx, PPCDeferredFpOp op,
                        int frt, int fra, int frb, int frc)
{
    g_assert_not_reached();
}

static void gen_fp_host_cmp(DisasContext *ctx, int bf, int fra, int frb)
{
    g_assert_not_reached();
}

static void gen_fp_host_fctiwz(DisasContext *ctx, int frt, int frb)
{
    g_assert_not_reached();
}

static void gen_fp_host_frsqrte(DisasContext *ctx, int frt, int frb)
{
    g_assert_not_reached();
}

static void gen_fp_host_lfs(DisasContext *ctx, int frt, TCGv_i32 val)
{
    g_assert_not_reached();
}

static void gen_fp_host_stfs(DisasContext *ctx, int frs, TCGv ea)
{
    g_assert_not_reached();
}

static void gen_host_fp_slow_paths(DisasContext *ctx)
{
}
#endif /* !CONFIG_USER_ONLY */

/***                       Floating-Point arithmetic                       ***/
static bool do_helper_acb(DisasContext *ctx, arg_A *a,
                          void (*helper)(TCGv_i64, TCGv_ptr, TCGv_i64,
                                         TCGv_i64, TCGv_i64),
                          PPCDeferredFpOp host_op)
{
    TCGv_i64 t0, t1, t2, t3;
    REQUIRE_INSNS_FLAGS(ctx, FLOAT);
    REQUIRE_FPU(ctx);
    if (!a->rc && rcg_fp(ctx, host_op, a->frt, a->fra, a->frc, a->frb)) {
        return true;
    }
    if (ctx->fp_host) {
        gen_fp_host(ctx, host_op, a->frt, a->fra, a->frc, a->frb);
        return true;
    }
    t0 = tcg_temp_new_i64();
    t1 = tcg_temp_new_i64();
    t2 = tcg_temp_new_i64();
    t3 = tcg_temp_new_i64();
    gen_reset_fpstatus();
    get_fpr(t0, a->fra);
    get_fpr(t1, a->frc);
    get_fpr(t2, a->frb);
    helper(t3, tcg_env, t0, t1, t2);
    set_fpr(a->frt, t3);
    gen_compute_fprf_float64(t3);
    if (unlikely(a->rc)) {
        gen_set_cr1_from_fpscr(ctx);
    }
    return true;
}

static bool do_helper_ab(DisasContext *ctx, arg_A_tab *a,
                         void (*helper)(TCGv_i64, TCGv_ptr, TCGv_i64,
                                        TCGv_i64),
                         PPCDeferredFpOp host_op)
{
    TCGv_i64 t0, t1, t2;
    REQUIRE_INSNS_FLAGS(ctx, FLOAT);
    REQUIRE_FPU(ctx);
    if (!a->rc && rcg_fp(ctx, host_op, a->frt, a->fra, a->frb, -1)) {
        return true;
    }
    if (ctx->fp_host) {
        gen_fp_host(ctx, host_op, a->frt, a->fra, a->frb, -1);
        return true;
    }
    t0 = tcg_temp_new_i64();
    t1 = tcg_temp_new_i64();
    t2 = tcg_temp_new_i64();
    gen_reset_fpstatus();
    get_fpr(t0, a->fra);
    get_fpr(t1, a->frb);
    helper(t2, tcg_env, t0, t1);
    set_fpr(a->frt, t2);
    gen_compute_fprf_float64(t2);
    if (unlikely(a->rc)) {
        gen_set_cr1_from_fpscr(ctx);
    }
    return true;
}

static bool do_helper_ac(DisasContext *ctx, arg_A_tac *a,
                         void (*helper)(TCGv_i64, TCGv_ptr, TCGv_i64,
                                        TCGv_i64),
                         PPCDeferredFpOp host_op)
{
    TCGv_i64 t0, t1, t2;
    REQUIRE_INSNS_FLAGS(ctx, FLOAT);
    REQUIRE_FPU(ctx);
    if (!a->rc && rcg_fp(ctx, host_op, a->frt, a->fra, a->frc, -1)) {
        return true;
    }
    if (ctx->fp_host) {
        gen_fp_host(ctx, host_op, a->frt, a->fra, a->frc, -1);
        return true;
    }
    t0 = tcg_temp_new_i64();
    t1 = tcg_temp_new_i64();
    t2 = tcg_temp_new_i64();
    gen_reset_fpstatus();
    get_fpr(t0, a->fra);
    get_fpr(t1, a->frc);
    helper(t2, tcg_env, t0, t1);
    set_fpr(a->frt, t2);
    gen_compute_fprf_float64(t2);
    if (unlikely(a->rc)) {
        gen_set_cr1_from_fpscr(ctx);
    }
    return true;
}

static bool do_round_convert(DisasContext *ctx, arg_X_tb_rc *a,
                             void (*helper)(TCGv_i64, TCGv_env, TCGv_i64),
                             bool set_fprf)
{
    TCGv_i64 t0, t1;
    REQUIRE_FPU(ctx);
    t0 = tcg_temp_new_i64();
    t1 = tcg_temp_new_i64();
    gen_reset_fpstatus();
    get_fpr(t0, a->rb);
    helper(t1, tcg_env, t0);
    set_fpr(a->rt, t1);
    if (set_fprf) {
        gen_helper_compute_fprf_float64(tcg_env, t1);
    }
    gen_helper_float_check_status(tcg_env);
    if (unlikely(a->rc)) {
        gen_set_cr1_from_fpscr(ctx);
    }
    return true;
}

static bool do_helper_bs(DisasContext *ctx, arg_A_tb *a,
                         void (*helper)(TCGv_i64, TCGv_ptr, TCGv_i64))
{
    TCGv_i64 t0, t1;
    REQUIRE_FPU(ctx);
    t0 = tcg_temp_new_i64();
    t1 = tcg_temp_new_i64();
    gen_reset_fpstatus();
    get_fpr(t0, a->frb);
    helper(t1, tcg_env, t0);
    set_fpr(a->frt, t1);
    gen_compute_fprf_float64(t1);
    if (unlikely(a->rc)) {
        gen_set_cr1_from_fpscr(ctx);
    }
    return true;
}

/* The last two for those that may run as an RCG gadget */
static bool do_round_convert_rcg(DisasContext *ctx, arg_X_tb_rc *a,
                                 void (*helper)(TCGv_i64, TCGv_env, TCGv_i64),
                                 bool set_fprf, PPCDeferredFpOp host_op)
{
    REQUIRE_FPU(ctx);
    if (!a->rc && rcg_fp(ctx, host_op, a->rt, a->rb, -1, -1)) {
        return true;
    }
    return do_round_convert(ctx, a, helper, set_fprf);
}

static bool do_helper_bs_rcg(DisasContext *ctx, arg_A_tb *a,
                             void (*helper)(TCGv_i64, TCGv_ptr, TCGv_i64),
                             PPCDeferredFpOp host_op)
{
    REQUIRE_FPU(ctx);
    if (!a->rc && rcg_fp(ctx, host_op, a->frt, a->frb, -1, -1)) {
        return true;
    }
    return do_helper_bs(ctx, a, helper);
}

static bool trans_FSEL(DisasContext *ctx, arg_A *a)
{
    TCGv_i64 t0, t1, t2, r;

    REQUIRE_INSNS_FLAGS(ctx, FLOAT_FSEL);
    REQUIRE_FPU(ctx);
    if (!a->rc && rcg_fp_move(ctx, RCG(FSEL), a->frt, a->fra, a->frc, a->frb)) {
        return true;
    }

    t0 = tcg_temp_new_i64();
    t1 = tcg_temp_new_i64();
    t2 = tcg_temp_new_i64();

    get_fpr(t0, a->fra);
    get_fpr(t1, a->frb);
    get_fpr(t2, a->frc);

    /* frc if fra >= 0, which -0 is, and frb if not, or if fra is a NaN */
    r = tcg_temp_new_i64();
    tcg_gen_movcond_i64(TCG_COND_GE, r, t0, tcg_constant_i64(0), t2, t1);
    tcg_gen_shli_i64(t0, t0, 1);
    tcg_gen_movcond_i64(TCG_COND_EQ, r, t0, tcg_constant_i64(0), t2, r);
    tcg_gen_movcond_i64(TCG_COND_GTU, r, t0, tcg_constant_i64(0x7ffull << 53),
                        t1, r);
    set_fpr(a->frt, r);
    if (a->rc) {
        gen_set_cr1_from_fpscr(ctx);
    }
    return true;
}

static bool do_helper_fsqrt(DisasContext *ctx, arg_A_tb *a,
                            void (*helper)(TCGv_i64, TCGv_ptr, TCGv_i64),
                            PPCDeferredFpOp host_op)
{
    TCGv_i64 t0, t1;

    REQUIRE_INSNS_FLAGS(ctx, FLOAT_FSQRT);
    REQUIRE_FPU(ctx);
    if (!a->rc && rcg_fp(ctx, host_op, a->frt, a->frb, -1, -1)) {
        return true;
    }

    t0 = tcg_temp_new_i64();
    t1 = tcg_temp_new_i64();

    gen_reset_fpstatus();
    get_fpr(t0, a->frb);
    helper(t1, tcg_env, t0);
    set_fpr(a->frt, t1);
    gen_compute_fprf_float64(t1);
    if (unlikely(a->rc != 0)) {
        gen_set_cr1_from_fpscr(ctx);
    }
    return true;
}

TRANS(FADD, do_helper_ab, gen_helper_FADD, PPC_FP_FADD);
TRANS(FADDS, do_helper_ab, gen_helper_FADDS, PPC_FP_FADDS);
TRANS(FSUB, do_helper_ab, gen_helper_FSUB, PPC_FP_FSUB);
TRANS(FSUBS, do_helper_ab, gen_helper_FSUBS, PPC_FP_FSUBS);
TRANS(FDIV, do_helper_ab, gen_helper_FDIV, PPC_FP_FDIV);
TRANS(FDIVS, do_helper_ab, gen_helper_FDIVS, PPC_FP_FDIVS);
TRANS(FMUL, do_helper_ac, gen_helper_FMUL, PPC_FP_FMUL);
TRANS(FMULS, do_helper_ac, gen_helper_FMULS, PPC_FP_FMULS);

TRANS(FMADD, do_helper_acb, gen_helper_FMADD, PPC_FP_FMADD);
TRANS(FMADDS, do_helper_acb, gen_helper_FMADDS, PPC_FP_FMADDS);
TRANS(FMSUB, do_helper_acb, gen_helper_FMSUB, PPC_FP_FMSUB);
TRANS(FMSUBS, do_helper_acb, gen_helper_FMSUBS, PPC_FP_FMSUBS);

TRANS(FNMADD, do_helper_acb, gen_helper_FNMADD, PPC_FP_FNMADD);
TRANS(FNMADDS, do_helper_acb, gen_helper_FNMADDS, PPC_FP_FNMADDS);
TRANS(FNMSUB, do_helper_acb, gen_helper_FNMSUB, PPC_FP_FNMSUB);
TRANS(FNMSUBS, do_helper_acb, gen_helper_FNMSUBS, PPC_FP_FNMSUBS);

TRANS_FLAGS(FLOAT_EXT, FRE, do_helper_bs, gen_helper_FRE);

static bool trans_FRES(DisasContext *ctx, arg_A_tb *a)
{
    REQUIRE_INSNS_FLAGS(ctx, FLOAT_FRES);
    if (ctx->fp_host && ctx->fpu_enabled) {
        gen_fp_host(ctx, PPC_FP_FRES, a->frt, a->frb, -1, -1);
        return true;
    }
    return do_helper_bs_rcg(ctx, a, gen_helper_FRES, PPC_FP_FRES);
}

static bool trans_FRSQRTE(DisasContext *ctx, arg_A_tb *a)
{
    REQUIRE_INSNS_FLAGS(ctx, FLOAT_FRSQRTE);
    if (ctx->fp_host && ctx->fpu_enabled) {
        gen_fp_host_frsqrte(ctx, a->frt, a->frb);
        return true;
    }
    return do_helper_bs_rcg(ctx, a, gen_helper_FRSQRTE, PPC_FP_FRSQRTE);
}

TRANS_FLAGS(FLOAT_FRSQRTES, FRSQRTES, do_helper_bs, gen_helper_FRSQRTES);

TRANS(FSQRT, do_helper_fsqrt, gen_helper_FSQRT, PPC_FP_FSQRT);
TRANS(FSQRTS, do_helper_fsqrt, gen_helper_FSQRTS, PPC_FP_FSQRTS);

/***                     Floating-Point round & convert                    ***/
static bool trans_FRSP(DisasContext *ctx, arg_X_tb_rc *a)
{
    REQUIRE_INSNS_FLAGS(ctx, FLOAT);
    if (ctx->fp_host && ctx->fpu_enabled) {
        gen_fp_host(ctx, PPC_FP_FRSP, a->rt, a->rb, -1, -1);
        return true;
    }
    return do_round_convert_rcg(ctx, a, gen_helper_FRSP, true,
                                PPC_FP_FRSP);
}


TRANS_FLAGS(FLOAT_EXT, FRIN, do_round_convert, gen_helper_FRIN, true);
TRANS_FLAGS(FLOAT_EXT, FRIZ, do_round_convert, gen_helper_FRIZ, true);
TRANS_FLAGS(FLOAT_EXT, FRIP, do_round_convert, gen_helper_FRIP, true);
TRANS_FLAGS(FLOAT_EXT, FRIM, do_round_convert, gen_helper_FRIM, true);

TRANS_FLAGS(FLOAT, FCTIW, do_round_convert_rcg,
            gen_helper_FCTIW, false, PPC_FP_FCTIW);
TRANS_FLAGS2(FP_CVT_ISA206, FCTIWU, do_round_convert, gen_helper_FCTIWU, false);

static bool trans_FCTIWZ(DisasContext *ctx, arg_X_tb_rc *a)
{
    REQUIRE_INSNS_FLAGS(ctx, FLOAT);
    if (ctx->fp_host && ctx->fpu_enabled) {
        gen_fp_host_fctiwz(ctx, a->rt, a->rb);
        return true;
    }
    return do_round_convert_rcg(ctx, a, gen_helper_FCTIWZ, false,
                                PPC_FP_FCTIWZ);
}


TRANS_FLAGS2(FP_CVT_ISA206, FCTIWUZ, do_round_convert, gen_helper_FCTIWUZ, false);

TRANS_FLAGS2(FP_CVT_S64, FCTID, do_round_convert_rcg,
             gen_helper_FCTID, false, PPC_FP_FCTID);
TRANS_FLAGS2(FP_CVT_ISA206, FCTIDU, do_round_convert, gen_helper_FCTIDU, false);
TRANS_FLAGS2(FP_CVT_S64, FCTIDZ, do_round_convert_rcg,
             gen_helper_FCTIDZ, false, PPC_FP_FCTIDZ);
TRANS_FLAGS2(FP_CVT_ISA206, FCTIDUZ, do_round_convert, gen_helper_FCTIDUZ, false);

TRANS_FLAGS2(FP_CVT_S64, FCFID, do_round_convert_rcg,
             gen_helper_FCFID, true, PPC_FP_FCFID);
TRANS_FLAGS2(FP_CVT_ISA206, FCFIDS, do_round_convert, gen_helper_FCFIDS, false);
TRANS_FLAGS2(FP_CVT_ISA206, FCFIDU, do_round_convert, gen_helper_FCFIDU, false);
TRANS_FLAGS2(FP_CVT_ISA206, FCFIDUS, do_round_convert, gen_helper_FCFIDUS, false);

static bool trans_FTDIV(DisasContext *ctx, arg_X_bf *a)
{
    TCGv_i64 t0, t1;
    REQUIRE_INSNS_FLAGS2(ctx, FP_TST_ISA206);
    REQUIRE_FPU(ctx);
    t0 = tcg_temp_new_i64();
    t1 = tcg_temp_new_i64();
    get_fpr(t0, a->ra);
    get_fpr(t1, a->rb);
    gen_helper_FTDIV(cpu_crf[a->bf], t0, t1);
    return true;
}

static bool trans_FTSQRT(DisasContext *ctx, arg_X_bf_b *a)
{
    TCGv_i64 t0;
    REQUIRE_INSNS_FLAGS2(ctx, FP_TST_ISA206);
    REQUIRE_FPU(ctx);
    t0 = tcg_temp_new_i64();
    get_fpr(t0, a->rb);
    gen_helper_FTSQRT(cpu_crf[a->bf], t0);
    return true;
}

/***                         Floating-Point compare                        ***/
static bool do_helper_cmp(DisasContext *ctx, arg_X_bf *a,
                          void (*helper)(TCGv_env, TCGv_i64, TCGv_i64,
                                         TCGv_i32), int rcg)
{
    TCGv_i32 crf;
    TCGv_i64 t0, t1;
    REQUIRE_INSNS_FLAGS(ctx, FLOAT);
    REQUIRE_FPU(ctx);
    if (rcg_fp_compare(ctx, rcg, a->bf, a->ra, a->rb)) {
        return true;
    }
    if (ctx->fp_host) {
        gen_fp_host_cmp(ctx, a->bf, a->ra, a->rb);
        return true;
    }
    t0 = tcg_temp_new_i64();
    t1 = tcg_temp_new_i64();
    gen_reset_fpstatus();
    crf = tcg_constant_i32(a->bf);
    get_fpr(t0, a->ra);
    get_fpr(t1, a->rb);
    helper(tcg_env, t0, t1, crf);
    gen_helper_float_check_status(tcg_env);
    return true;
}

TRANS(FCMPU, do_helper_cmp, gen_helper_FCMPU, RCG(FCMPU));
TRANS(FCMPO, do_helper_cmp, gen_helper_FCMPO, RCG(FCMPO));

/***                         Floating-point move                           ***/

/* fmr  - fmr. */
/* XXX: beware that fmr never checks for NaNs nor update FPSCR */
static bool trans_FMR(DisasContext *ctx, arg_FMR *a)
{
    TCGv_i64 t0;
    REQUIRE_INSNS_FLAGS(ctx, FLOAT);
    REQUIRE_FPU(ctx);
    if (!a->rc && rcg_fp_move(ctx, RCG(FMR), a->rt, a->rb, -1, -1)) {
        return true;
    }
    t0 = tcg_temp_new_i64();
    get_fpr(t0, a->rb);
    set_fpr(a->rt, t0);
    if (unlikely(a->rc)) {
        gen_set_cr1_from_fpscr(ctx);
    }
    return true;
}

/* XXX: beware that f{neg, abs, nabs} never checks for NaNs nor update FPSCR */
static bool do_move_b(DisasContext *ctx, arg_X_tb_rc *a, int64_t val,
                      void (*tcg_op)(TCGv_i64, TCGv_i64, int64_t), int rcg)
{
    TCGv_i64 t0, t1;
    REQUIRE_INSNS_FLAGS(ctx, FLOAT);
    REQUIRE_FPU(ctx);
    if (!a->rc && rcg_fp_move(ctx, rcg, a->rt, a->rb, -1, -1)) {
        return true;
    }
    t0 = tcg_temp_new_i64();
    t1 = tcg_temp_new_i64();
    get_fpr(t0, a->rb);
    tcg_op(t1, t0, val);
    set_fpr(a->rt, t1);
    if (unlikely(a->rc)) {
        gen_set_cr1_from_fpscr(ctx);
    }
    return true;
}

TRANS(FNEG, do_move_b, 1ULL << 63, tcg_gen_xori_i64, RCG(FNEG));
TRANS(FABS, do_move_b, ~(1ULL << 63), tcg_gen_andi_i64, RCG(FABS));
TRANS(FNABS, do_move_b, 1ULL << 63, tcg_gen_ori_i64, RCG(FNABS));

/* fcpsgn: PowerPC 2.05 specification */
/* XXX: beware that fcpsgn never checks for NaNs nor update FPSCR */
static bool trans_FCPSGN(DisasContext *ctx, arg_FCPSGN *a)
{
    TCGv_i64 t0, t1, t2;
    REQUIRE_INSNS_FLAGS2(ctx, ISA205);
    REQUIRE_FPU(ctx);
    t0 = tcg_temp_new_i64();
    t1 = tcg_temp_new_i64();
    t2 = tcg_temp_new_i64();
    get_fpr(t0, a->ra);
    get_fpr(t1, a->rb);
    tcg_gen_deposit_i64(t2, t0, t1, 0, 63);
    set_fpr(a->rt, t2);
    if (unlikely(a->rc)) {
        gen_set_cr1_from_fpscr(ctx);
    }
    return true;
}

static bool trans_FMRGEW(DisasContext *ctx, arg_FMRGEW *a)
{
    TCGv_i64 t0, t1, t2;
    REQUIRE_INSNS_FLAGS2(ctx, ISA207);
    REQUIRE_FPU(ctx);
    t0 = tcg_temp_new_i64();
    t1 = tcg_temp_new_i64();
    t2 = tcg_temp_new_i64();
    get_fpr(t1, a->rb);
    tcg_gen_shri_i64(t0, t1, 32);
    get_fpr(t1, a->ra);
    tcg_gen_deposit_i64(t2, t1, t0, 0, 32);
    set_fpr(a->rt, t2);
    return true;
}

static bool trans_FMRGOW(DisasContext *ctx, arg_FMRGOW *a)
{
    TCGv_i64 t0, t1, t2;
    REQUIRE_INSNS_FLAGS2(ctx, ISA207);
    REQUIRE_FPU(ctx);
    t0 = tcg_temp_new_i64();
    t1 = tcg_temp_new_i64();
    t2 = tcg_temp_new_i64();
    get_fpr(t0, a->rb);
    get_fpr(t1, a->ra);
    tcg_gen_deposit_i64(t2, t0, t1, 32, 32);
    set_fpr(a->rt, t2);
    return true;
}

/***                  Floating-Point status & ctrl register                ***/

/* mcrfs */
static void gen_mcrfs(DisasContext *ctx)
{
    TCGv tmp = tcg_temp_new();
    TCGv_i32 tmask;
    TCGv_i64 tnew_fpscr = tcg_temp_new_i64();
    int bfa;
    int nibble;
    int shift;

    if (unlikely(!ctx->fpu_enabled)) {
        gen_exception(ctx, POWERPC_EXCP_FPU);
        return;
    }
    bfa = crfS(ctx->opcode);
    nibble = 7 - bfa;
    shift = 4 * nibble;
    gen_reset_fpstatus();       /* brings FPSCR up to date */
    tcg_gen_shri_tl(tmp, cpu_fpscr, shift);
    tcg_gen_trunc_tl_i32(cpu_crf[crfD(ctx->opcode)], tmp);
    tcg_gen_andi_i32(cpu_crf[crfD(ctx->opcode)], cpu_crf[crfD(ctx->opcode)],
                     0xf);
    tcg_gen_extu_tl_i64(tnew_fpscr, cpu_fpscr);
    /* Only the exception bits (including FX) should be cleared if read */
    tcg_gen_andi_i64(tnew_fpscr, tnew_fpscr,
                     ~(MAKE_64BIT_MASK(shift, 4) & FP_EX_CLEAR_BITS));
    /* FEX and VX need to be updated, so don't set fpscr directly */
    tmask = tcg_constant_i32(1 << nibble);
    gen_helper_store_fpscr(tcg_env, tnew_fpscr, tmask);
    gen_fpscr_written(ctx);
}

static TCGv_i64 place_from_fpscr(int rt, uint64_t mask)
{
    TCGv_i64 fpscr = tcg_temp_new_i64();
    TCGv_i64 fpscr_masked = tcg_temp_new_i64();

    tcg_gen_extu_tl_i64(fpscr, cpu_fpscr);
    tcg_gen_andi_i64(fpscr_masked, fpscr, mask);
    set_fpr(rt, fpscr_masked);

    return fpscr;
}

static void store_fpscr_masked(TCGv_i64 fpscr, uint64_t clear_mask,
                               TCGv_i64 set_mask, uint32_t store_mask)
{
    TCGv_i64 fpscr_masked = tcg_temp_new_i64();
    TCGv_i32 st_mask = tcg_constant_i32(store_mask);

    tcg_gen_andi_i64(fpscr_masked, fpscr, ~clear_mask);
    tcg_gen_or_i64(fpscr_masked, fpscr_masked, set_mask);
    gen_helper_store_fpscr(tcg_env, fpscr_masked, st_mask);
}

static bool trans_MFFS_ISA207(DisasContext *ctx, arg_X_t_rc *a)
{
    if (!(ctx->insns_flags2 & PPC2_ISA300)) {
        /*
         * Before Power ISA v3.0, MFFS bits 11~15 were reserved, any instruction
         * with OPCD=63 and XO=583 should be decoded as MFFS.
         */
        return trans_MFFS(ctx, a);
    }
    /*
     * For Power ISA v3.0+, return false and let the pattern group
     * select the correct instruction.
     */
    return false;
}

static bool trans_MFFS(DisasContext *ctx, arg_X_t_rc *a)
{
    REQUIRE_FPU(ctx);

    gen_reset_fpstatus();
    place_from_fpscr(a->rt, UINT64_MAX);
    if (a->rc) {
        gen_set_cr1_from_fpscr(ctx);
    }
    return true;
}

static bool trans_MFFSCE(DisasContext *ctx, arg_X_t *a)
{
    TCGv_i64 fpscr;

    REQUIRE_FPU(ctx);

    gen_reset_fpstatus();
    fpscr = place_from_fpscr(a->rt, UINT64_MAX);
    store_fpscr_masked(fpscr, FP_ENABLES, tcg_constant_i64(0), 0x0003);
    gen_fpscr_written(ctx);
    return true;
}

static bool trans_MFFSCRN(DisasContext *ctx, arg_X_tb *a)
{
    TCGv_i64 t1, fpscr;

    REQUIRE_FPU(ctx);

    t1 = tcg_temp_new_i64();
    get_fpr(t1, a->rb);
    tcg_gen_andi_i64(t1, t1, FP_RN);

    gen_reset_fpstatus();
    fpscr = place_from_fpscr(a->rt, FP_DRN | FP_ENABLES | FP_NI | FP_RN);
    store_fpscr_masked(fpscr, FP_RN, t1, 0x0001);
    gen_fpscr_written(ctx);
    return true;
}

static bool trans_MFFSCDRN(DisasContext *ctx, arg_X_tb *a)
{
    TCGv_i64 t1, fpscr;

    REQUIRE_FPU(ctx);

    t1 = tcg_temp_new_i64();
    get_fpr(t1, a->rb);
    tcg_gen_andi_i64(t1, t1, FP_DRN);

    gen_reset_fpstatus();
    fpscr = place_from_fpscr(a->rt, FP_DRN | FP_ENABLES | FP_NI | FP_RN);
    store_fpscr_masked(fpscr, FP_DRN, t1, 0x0100);
    return true;
}

static bool trans_MFFSCRNI(DisasContext *ctx, arg_X_imm2 *a)
{
    TCGv_i64 t1, fpscr;

    REQUIRE_FPU(ctx);

    t1 = tcg_temp_new_i64();
    tcg_gen_movi_i64(t1, a->imm);

    gen_reset_fpstatus();
    fpscr = place_from_fpscr(a->rt, FP_DRN | FP_ENABLES | FP_NI | FP_RN);
    store_fpscr_masked(fpscr, FP_RN, t1, 0x0001);
    gen_fpscr_written(ctx);
    return true;
}

static bool trans_MFFSCDRNI(DisasContext *ctx, arg_X_imm3 *a)
{
    TCGv_i64 t1, fpscr;

    REQUIRE_FPU(ctx);

    t1 = tcg_temp_new_i64();
    tcg_gen_movi_i64(t1, (uint64_t)a->imm << FPSCR_DRN0);

    gen_reset_fpstatus();
    fpscr = place_from_fpscr(a->rt, FP_DRN | FP_ENABLES | FP_NI | FP_RN);
    store_fpscr_masked(fpscr, FP_DRN, t1, 0x0100);
    return true;
}

static bool trans_MFFSL(DisasContext *ctx, arg_X_t *a)
{
    REQUIRE_FPU(ctx);

    gen_reset_fpstatus();
    place_from_fpscr(a->rt, FP_DRN | FP_STATUS | FP_ENABLES | FP_NI | FP_RN);
    return true;
}

/* mtfsb0 */
static void gen_mtfsb0(DisasContext *ctx)
{
    uint8_t crb;

    if (unlikely(!ctx->fpu_enabled)) {
        gen_exception(ctx, POWERPC_EXCP_FPU);
        return;
    }
    crb = 31 - crbD(ctx->opcode);
    gen_reset_fpstatus();
    if (likely(crb != FPSCR_FEX && crb != FPSCR_VX)) {
        gen_helper_fpscr_clrbit(tcg_env, tcg_constant_i32(crb));
    }
    if (unlikely(Rc(ctx->opcode) != 0)) {
        tcg_gen_trunc_tl_i32(cpu_crf[1], cpu_fpscr);
        tcg_gen_shri_i32(cpu_crf[1], cpu_crf[1], FPSCR_OX);
    }
    gen_fpscr_written(ctx);
}

/* mtfsb1 */
static void gen_mtfsb1(DisasContext *ctx)
{
    uint8_t crb;

    if (unlikely(!ctx->fpu_enabled)) {
        gen_exception(ctx, POWERPC_EXCP_FPU);
        return;
    }
    crb = 31 - crbD(ctx->opcode);
    /* XXX: we pretend we can only do IEEE floating-point computations */
    if (likely(crb != FPSCR_FEX && crb != FPSCR_VX && crb != FPSCR_NI)) {
        gen_helper_fpscr_setbit(tcg_env, tcg_constant_i32(crb));
    }
    if (unlikely(Rc(ctx->opcode) != 0)) {
        tcg_gen_trunc_tl_i32(cpu_crf[1], cpu_fpscr);
        tcg_gen_shri_i32(cpu_crf[1], cpu_crf[1], FPSCR_OX);
    }
    /* We can raise a deferred exception */
    gen_helper_fpscr_check_status(tcg_env);
    gen_fpscr_written(ctx);
}

/* mtfsf */
static void gen_mtfsf(DisasContext *ctx)
{
    TCGv_i32 t0;
    TCGv_i64 t1;
    int flm, l, w;

    if (unlikely(!ctx->fpu_enabled)) {
        gen_exception(ctx, POWERPC_EXCP_FPU);
        return;
    }
    flm = FPFLM(ctx->opcode);
    l = FPL(ctx->opcode);
    w = FPW(ctx->opcode);
    if (unlikely(w & !(ctx->insns_flags2 & PPC2_ISA205))) {
        gen_inval_exception(ctx, POWERPC_EXCP_INVAL_INVAL);
        return;
    }
    if (!l) {
        t0 = tcg_constant_i32(flm << (w * 8));
    } else if (ctx->insns_flags2 & PPC2_ISA205) {
        t0 = tcg_constant_i32(0xffff);
    } else {
        t0 = tcg_constant_i32(0xff);
    }
    t1 = tcg_temp_new_i64();
    get_fpr(t1, rB(ctx->opcode));
    gen_helper_store_fpscr(tcg_env, t1, t0);
    if (unlikely(Rc(ctx->opcode) != 0)) {
        tcg_gen_trunc_tl_i32(cpu_crf[1], cpu_fpscr);
        tcg_gen_shri_i32(cpu_crf[1], cpu_crf[1], FPSCR_OX);
    }
    /* We can raise a deferred exception */
    gen_helper_fpscr_check_status(tcg_env);
    gen_fpscr_written(ctx);
}

/* mtfsfi */
static void gen_mtfsfi(DisasContext *ctx)
{
    int bf, sh, w;
    TCGv_i64 t0;
    TCGv_i32 t1;

    if (unlikely(!ctx->fpu_enabled)) {
        gen_exception(ctx, POWERPC_EXCP_FPU);
        return;
    }
    w = FPW(ctx->opcode);
    bf = FPBF(ctx->opcode);
    if (unlikely(w & !(ctx->insns_flags2 & PPC2_ISA205))) {
        gen_inval_exception(ctx, POWERPC_EXCP_INVAL_INVAL);
        return;
    }
    sh = (8 * w) + 7 - bf;
    t0 = tcg_constant_i64(((uint64_t)FPIMM(ctx->opcode)) << (4 * sh));
    t1 = tcg_constant_i32(1 << sh);
    gen_helper_store_fpscr(tcg_env, t0, t1);
    if (unlikely(Rc(ctx->opcode) != 0)) {
        tcg_gen_trunc_tl_i32(cpu_crf[1], cpu_fpscr);
        tcg_gen_shri_i32(cpu_crf[1], cpu_crf[1], FPSCR_OX);
    }
    /* We can raise a deferred exception */
    gen_helper_fpscr_check_status(tcg_env);
    gen_fpscr_written(ctx);
}

static void gen_qemu_ld32fs(DisasContext *ctx, TCGv_i64 dest, TCGv addr)
{
    TCGv_i32 tmp = tcg_temp_new_i32();
    tcg_gen_qemu_ld_i32(tmp, addr, ctx->mem_idx, DEF_MEMOP(MO_UL));
    gen_helper_todouble(dest, tmp);
}

/* lfdepx (external PID lfdx) */
static void gen_lfdepx(DisasContext *ctx)
{
    TCGv EA;
    TCGv_i64 t0;
    CHK_SV(ctx);
    if (unlikely(!ctx->fpu_enabled)) {
        gen_exception(ctx, POWERPC_EXCP_FPU);
        return;
    }
    gen_set_access_type(ctx, ACCESS_FLOAT);
    EA = tcg_temp_new();
    t0 = tcg_temp_new_i64();
    gen_addr_reg_index(ctx, EA);
    tcg_gen_qemu_ld_i64(t0, EA, PPC_TLB_EPID_LOAD, DEF_MEMOP(MO_UQ));
    set_fpr(rD(ctx->opcode), t0);
}

/* lfdp */
static void gen_lfdp(DisasContext *ctx)
{
    TCGv EA;
    TCGv_i64 t0;
    if (unlikely(!ctx->fpu_enabled)) {
        gen_exception(ctx, POWERPC_EXCP_FPU);
        return;
    }
    gen_set_access_type(ctx, ACCESS_FLOAT);
    EA = tcg_temp_new();
    gen_addr_imm_index(ctx, EA, 0);
    t0 = tcg_temp_new_i64();
    /*
     * We only need to swap high and low halves. gen_qemu_ld64_i64
     * does necessary 64-bit byteswap already.
     */
    if (unlikely(ctx->le_mode)) {
        gen_qemu_ld64_i64(ctx, t0, EA);
        set_fpr(rD(ctx->opcode) + 1, t0);
        tcg_gen_addi_tl(EA, EA, 8);
        gen_qemu_ld64_i64(ctx, t0, EA);
        set_fpr(rD(ctx->opcode), t0);
    } else {
        gen_qemu_ld64_i64(ctx, t0, EA);
        set_fpr(rD(ctx->opcode), t0);
        tcg_gen_addi_tl(EA, EA, 8);
        gen_qemu_ld64_i64(ctx, t0, EA);
        set_fpr(rD(ctx->opcode) + 1, t0);
    }
}

/* lfdpx */
static void gen_lfdpx(DisasContext *ctx)
{
    TCGv EA;
    TCGv_i64 t0;
    if (unlikely(!ctx->fpu_enabled)) {
        gen_exception(ctx, POWERPC_EXCP_FPU);
        return;
    }
    gen_set_access_type(ctx, ACCESS_FLOAT);
    EA = tcg_temp_new();
    gen_addr_reg_index(ctx, EA);
    t0 = tcg_temp_new_i64();
    /*
     * We only need to swap high and low halves. gen_qemu_ld64_i64
     * does necessary 64-bit byteswap already.
     */
    if (unlikely(ctx->le_mode)) {
        gen_qemu_ld64_i64(ctx, t0, EA);
        set_fpr(rD(ctx->opcode) + 1, t0);
        tcg_gen_addi_tl(EA, EA, 8);
        gen_qemu_ld64_i64(ctx, t0, EA);
        set_fpr(rD(ctx->opcode), t0);
    } else {
        gen_qemu_ld64_i64(ctx, t0, EA);
        set_fpr(rD(ctx->opcode), t0);
        tcg_gen_addi_tl(EA, EA, 8);
        gen_qemu_ld64_i64(ctx, t0, EA);
        set_fpr(rD(ctx->opcode) + 1, t0);
    }
}

/* lfiwax */
static void gen_lfiwax(DisasContext *ctx)
{
    TCGv EA;
    TCGv t0;
    TCGv_i64 t1;
    if (unlikely(!ctx->fpu_enabled)) {
        gen_exception(ctx, POWERPC_EXCP_FPU);
        return;
    }
    gen_set_access_type(ctx, ACCESS_FLOAT);
    EA = tcg_temp_new();
    t0 = tcg_temp_new();
    t1 = tcg_temp_new_i64();
    gen_addr_reg_index(ctx, EA);
    gen_qemu_ld32s(ctx, t0, EA);
    tcg_gen_ext_tl_i64(t1, t0);
    set_fpr(rD(ctx->opcode), t1);
}

/* lfiwzx */
static void gen_lfiwzx(DisasContext *ctx)
{
    TCGv EA;
    TCGv_i64 t0;
    if (unlikely(!ctx->fpu_enabled)) {
        gen_exception(ctx, POWERPC_EXCP_FPU);
        return;
    }
    gen_set_access_type(ctx, ACCESS_FLOAT);
    EA = tcg_temp_new();
    t0 = tcg_temp_new_i64();
    gen_addr_reg_index(ctx, EA);
    gen_qemu_ld32u_i64(ctx, t0, EA);
    set_fpr(rD(ctx->opcode), t0);
}

/* SINGLE() in the Power ISA, which helper_tosingle() has too */
static void gen_tosingle(TCGv_i32 dst, TCGv_i64 src)
{
    TCGv_i64 exp = tcg_temp_new_i64();
    TCGv_i64 normal = tcg_temp_new_i64();
    TCGv_i64 tiny = tcg_temp_new_i64();
    TCGv_i64 t = tcg_temp_new_i64();

    /* No denormalization required, for infinities and NaNs too */
    tcg_gen_shri_i64(t, src, 62);
    tcg_gen_extract_i64(normal, src, 29, 30);
    tcg_gen_deposit_i64(normal, normal, t, 30, 2);

    /*
     * A single denormal: shift the fraction with its implicit bit.  All of
     * it is shifted out for zero, and for numbers too small for a single.
     */
    tcg_gen_extract_i64(exp, src, 52, 11);
    tcg_gen_subfi_i64(t, 896 + 30, exp);
    tcg_gen_umin_i64(t, t, tcg_constant_i64(63));
    tcg_gen_deposit_i64(tiny, src, tcg_constant_i64(1), 52, 12);
    tcg_gen_shr_i64(tiny, tiny, t);
    tcg_gen_shri_i64(t, src, 63);
    tcg_gen_deposit_i64(tiny, tiny, t, 31, 1);

    tcg_gen_movcond_i64(TCG_COND_GTU, t, exp, tcg_constant_i64(896),
                        normal, tiny);
    tcg_gen_extrl_i64_i32(dst, t);
}

static void gen_qemu_st32fs(DisasContext *ctx, TCGv_i64 src, TCGv addr)
{
    TCGv_i32 tmp = tcg_temp_new_i32();
    gen_tosingle(tmp, src);
    tcg_gen_qemu_st_i32(tmp, addr, ctx->mem_idx, DEF_MEMOP(MO_UL));
}

/* stfdepx (external PID lfdx) */
static void gen_stfdepx(DisasContext *ctx)
{
    TCGv EA;
    TCGv_i64 t0;
    CHK_SV(ctx);
    if (unlikely(!ctx->fpu_enabled)) {
        gen_exception(ctx, POWERPC_EXCP_FPU);
        return;
    }
    gen_set_access_type(ctx, ACCESS_FLOAT);
    EA = tcg_temp_new();
    t0 = tcg_temp_new_i64();
    gen_addr_reg_index(ctx, EA);
    get_fpr(t0, rD(ctx->opcode));
    tcg_gen_qemu_st_i64(t0, EA, PPC_TLB_EPID_STORE, DEF_MEMOP(MO_UQ));
}

/* stfdp */
static void gen_stfdp(DisasContext *ctx)
{
    TCGv EA;
    TCGv_i64 t0;
    if (unlikely(!ctx->fpu_enabled)) {
        gen_exception(ctx, POWERPC_EXCP_FPU);
        return;
    }
    gen_set_access_type(ctx, ACCESS_FLOAT);
    EA = tcg_temp_new();
    t0 = tcg_temp_new_i64();
    gen_addr_imm_index(ctx, EA, 0);
    /*
     * We only need to swap high and low halves. gen_qemu_st64_i64
     * does necessary 64-bit byteswap already.
     */
    if (unlikely(ctx->le_mode)) {
        get_fpr(t0, rD(ctx->opcode) + 1);
        gen_qemu_st64_i64(ctx, t0, EA);
        tcg_gen_addi_tl(EA, EA, 8);
        get_fpr(t0, rD(ctx->opcode));
        gen_qemu_st64_i64(ctx, t0, EA);
    } else {
        get_fpr(t0, rD(ctx->opcode));
        gen_qemu_st64_i64(ctx, t0, EA);
        tcg_gen_addi_tl(EA, EA, 8);
        get_fpr(t0, rD(ctx->opcode) + 1);
        gen_qemu_st64_i64(ctx, t0, EA);
    }
}

/* stfdpx */
static void gen_stfdpx(DisasContext *ctx)
{
    TCGv EA;
    TCGv_i64 t0;
    if (unlikely(!ctx->fpu_enabled)) {
        gen_exception(ctx, POWERPC_EXCP_FPU);
        return;
    }
    gen_set_access_type(ctx, ACCESS_FLOAT);
    EA = tcg_temp_new();
    t0 = tcg_temp_new_i64();
    gen_addr_reg_index(ctx, EA);
    /*
     * We only need to swap high and low halves. gen_qemu_st64_i64
     * does necessary 64-bit byteswap already.
     */
    if (unlikely(ctx->le_mode)) {
        get_fpr(t0, rD(ctx->opcode) + 1);
        gen_qemu_st64_i64(ctx, t0, EA);
        tcg_gen_addi_tl(EA, EA, 8);
        get_fpr(t0, rD(ctx->opcode));
        gen_qemu_st64_i64(ctx, t0, EA);
    } else {
        get_fpr(t0, rD(ctx->opcode));
        gen_qemu_st64_i64(ctx, t0, EA);
        tcg_gen_addi_tl(EA, EA, 8);
        get_fpr(t0, rD(ctx->opcode) + 1);
        gen_qemu_st64_i64(ctx, t0, EA);
    }
}

/* Optional: */
static inline void gen_qemu_st32fiw(DisasContext *ctx, TCGv_i64 arg1, TCGv arg2)
{
    TCGv t0 = tcg_temp_new();
    tcg_gen_trunc_i64_tl(t0, arg1),
    gen_qemu_st32(ctx, t0, arg2);
}
/* stfiwx */
static void gen_stfiwx(DisasContext *ctx)
{
    TCGv EA;
    TCGv_i64 t0;
    if (unlikely(!ctx->fpu_enabled)) {
        gen_exception(ctx, POWERPC_EXCP_FPU);
        return;
    }
    if (rcg_stfiwx(ctx, rS(ctx->opcode), rA(ctx->opcode), rB(ctx->opcode))) {
        return;
    }
    gen_set_access_type(ctx, ACCESS_FLOAT);
    EA = tcg_temp_new();
    t0 = tcg_temp_new_i64();
    gen_addr_reg_index(ctx, EA);
    get_fpr(t0, rS(ctx->opcode));
    gen_qemu_st32fiw(ctx, t0, EA);
}

/*            Floating-point Load/Store Instructions                         */
/* EA = (ra|0) + rb, or + si if rb is -1 */
static bool do_lsfpsd(DisasContext *ctx, int rt, int ra, int rb, target_long si,
                      bool update, bool store, bool single)
{
    TCGv ea;
    TCGv_i64 t0;
    REQUIRE_INSNS_FLAGS(ctx, FLOAT);
    REQUIRE_FPU(ctx);
    if (update && ra == 0) {
        gen_invalid(ctx);
        return true;
    }
    if (rcg_fp_load_store(ctx, store, single, rt, ra, rb, si, update)) {
        return true;
    }
    gen_set_access_type(ctx, ACCESS_FLOAT);
    t0 = tcg_temp_new_i64();
    ea = do_ea_calc(ctx, ra, rb < 0 ? tcg_constant_tl(si) : cpu_gpr[rb]);
    if (store && single && ctx->fp_host_cvt) {
        gen_fp_host_stfs(ctx, rt, ea);
    } else if (store) {
        get_fpr(t0, rt);
        if (single) {
            gen_qemu_st32fs(ctx, t0, ea);
        } else {
            gen_qemu_st64_i64(ctx, t0, ea);
        }
    } else if (single && ctx->fp_host_cvt) {
        TCGv_i32 val = tcg_temp_new_i32();

        tcg_gen_qemu_ld_i32(val, ea, ctx->mem_idx, DEF_MEMOP(MO_UL));
        if (update) {
            tcg_gen_mov_tl(cpu_gpr[ra], ea);
        }
        gen_fp_host_lfs(ctx, rt, val);
        return true;
    } else {
        if (single) {
            gen_qemu_ld32fs(ctx, t0, ea);
        } else {
            gen_qemu_ld64_i64(ctx, t0, ea);
        }
        set_fpr(rt, t0);
    }
    if (update) {
        tcg_gen_mov_tl(cpu_gpr[ra], ea);
    }
    return true;
}

static bool do_lsfp_D(DisasContext *ctx, arg_D *a, bool update, bool store,
                      bool single)
{
    return do_lsfpsd(ctx, a->rt, a->ra, -1, a->si, update, store, single);
}

static bool do_lsfp_PLS_D(DisasContext *ctx, arg_PLS_D *a, bool update,
                          bool store, bool single)
{
    arg_D d;
    if (!resolve_PLS_D(ctx, &d, a)) {
        return true;
    }
    return do_lsfp_D(ctx, &d, update, store, single);
}

static bool do_lsfp_X(DisasContext *ctx, arg_X *a, bool update,
                      bool store, bool single)
{
    return do_lsfpsd(ctx, a->rt, a->ra, a->rb, 0, update, store, single);
}

TRANS(LFS, do_lsfp_D, false, false, true)
TRANS(LFSU, do_lsfp_D, true, false, true)
TRANS(LFSX, do_lsfp_X, false, false, true)
TRANS(LFSUX, do_lsfp_X, true, false, true)
TRANS(PLFS, do_lsfp_PLS_D, false, false, true)

TRANS(LFD, do_lsfp_D, false, false, false)
TRANS(LFDU, do_lsfp_D, true, false, false)
TRANS(LFDX, do_lsfp_X, false, false, false)
TRANS(LFDUX, do_lsfp_X, true, false, false)
TRANS(PLFD, do_lsfp_PLS_D, false, false, false)

TRANS(STFS, do_lsfp_D, false, true, true)
TRANS(STFSU, do_lsfp_D, true, true, true)
TRANS(STFSX, do_lsfp_X, false, true, true)
TRANS(STFSUX, do_lsfp_X, true, true, true)
TRANS(PSTFS, do_lsfp_PLS_D, false, true, true)

TRANS(STFD, do_lsfp_D, false, true, false)
TRANS(STFDU, do_lsfp_D, true, true, false)
TRANS(STFDX, do_lsfp_X, false, true, false)
TRANS(STFDUX, do_lsfp_X, true, true, false)
TRANS(PSTFD, do_lsfp_PLS_D, false, true, false)

#undef GEN_LDF
#undef GEN_LDUF
#undef GEN_LDUXF
#undef GEN_LDXF
#undef GEN_LDFS

#undef GEN_STF
#undef GEN_STUF
#undef GEN_STUXF
#undef GEN_STXF
#undef GEN_STFS
