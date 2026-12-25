/*
 * Tiny Code Threaded Intepreter for QEMU
 *
 * Copyright (c) 2021 Kate Temkin
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */


// Rich disassembly is nice in theory, but it's -slow-.
//#define TCTI_GADGET_RICH_DISASSEMBLY

#define TCTI_GADGET_IMMEDIATE_ARRAY_LEN 64

// Specify the shape of the stack our runtime will use.
#define TCG_TARGET_CALL_STACK_OFFSET    0
#define TCG_TARGET_STACK_ALIGN          16
#define TCG_TARGET_CALL_ARG_I32         TCG_CALL_ARG_NORMAL
#define TCG_TARGET_CALL_ARG_I64         TCG_CALL_ARG_NORMAL
/* AAPCS64 wants an even register for these, but the Darwin ABI does not. */
#ifdef CONFIG_DARWIN
#define TCG_TARGET_CALL_ARG_I128        TCG_CALL_ARG_NORMAL
#else
#define TCG_TARGET_CALL_ARG_I128        TCG_CALL_ARG_EVEN
#endif
#define TCG_TARGET_CALL_RET_I128        TCG_CALL_RET_NORMAL

#ifdef CONFIG_USER_ONLY
#error TCTI currently only supports use of the soft MMU.
#endif

#include "disas/dis-asm.h"
#include "tcg/tcg-inline-fp.h"
#include "tcti-gadget-defs.h"
#include "trace/trace-accel_tcg.h"

/* The helper the lookup gadgets stand in for (accel/tcg/tcg-runtime.h). */
const void *helper_lookup_tb_ptr(CPUArchState *env);

// Grab our gadget headers.
#include "tcg/tcti_gadgets.h"

/********************************
 *  TCG Constraints Definitions *
 ********************************/

static TCGConstraintSetIndex
tcg_target_op_def(TCGOpcode op, TCGType type, unsigned flags)
{
    switch (op) {
    //
    // Vector ops.
    //
    case INDEX_op_add_vec:
    case INDEX_op_sub_vec:
    case INDEX_op_mul_vec:
    case INDEX_op_xor_vec:
    case INDEX_op_ssadd_vec:
    case INDEX_op_sssub_vec:
    case INDEX_op_usadd_vec:
    case INDEX_op_ussub_vec:
    case INDEX_op_smax_vec:
    case INDEX_op_smin_vec:
    case INDEX_op_umax_vec:
    case INDEX_op_umin_vec:
    case INDEX_op_shlv_vec:
    case INDEX_op_shrv_vec:
    case INDEX_op_sarv_vec:
    case INDEX_op_aa64_sshl_vec:
        return C_O1_I2(w, w, w);
    case INDEX_op_not_vec:
    case INDEX_op_neg_vec:
    case INDEX_op_abs_vec:
    case INDEX_op_shli_vec:
    case INDEX_op_shri_vec:
    case INDEX_op_sari_vec:
        return C_O1_I1(w, w);
    case INDEX_op_ld_vec:
    case INDEX_op_dupm_vec:
        return C_O1_I1(w, r);
    case INDEX_op_st_vec:
        return C_O0_I2(w, r);
    case INDEX_op_dup_vec:
        return C_O1_I1(w, wr);
    case INDEX_op_or_vec:
    case INDEX_op_andc_vec:
        return C_O1_I2(w, w, w);
    case INDEX_op_and_vec:
    case INDEX_op_orc_vec:
        return C_O1_I2(w, w, w);
    case INDEX_op_cmp_vec:
        return C_O1_I2(w, w, w);
    case INDEX_op_bitsel_vec:
        return C_O1_I3(w, w, w, w);
    case INDEX_op_aa64_sli_vec:
        return C_O1_I2(w, 0, w);

    default:
        return C_NotImplemented;
    }
}

static const int tcg_target_reg_alloc_order[] = {

    // General purpose registers, in preference-of-allocation order.
    TCG_REG_R8,
    TCG_REG_R9,
    TCG_REG_R10,
    TCG_REG_R11,
    TCG_REG_R12,
    TCG_REG_R13,
    TCG_REG_R0,
    TCG_REG_R1,
    TCG_REG_R2,
    TCG_REG_R3,
    TCG_REG_R4,
    TCG_REG_R5,
    TCG_REG_R6,
    TCG_REG_R7,

    // Note: we do not allocate R14 or R15, as they're used for our
    // special-purpose values.

    /*
     * We use half of the high 16 vector registers, as the lower ones are partly
     * call-saved, and gadgets with three operands grow with the cube of their
     * number.
     */
    TCG_REG_V16, TCG_REG_V17, TCG_REG_V18, TCG_REG_V19,
    TCG_REG_V20, TCG_REG_V21, TCG_REG_V22, TCG_REG_V23,
};
QEMU_BUILD_BUG_ON(TCG_TARGET_VEC_REGS != 8);

static const int tcg_target_call_iarg_regs[] = {
    TCG_REG_R0,
    TCG_REG_R1,
    TCG_REG_R2,
    TCG_REG_R3,
    TCG_REG_R4,
    TCG_REG_R5,
    TCG_REG_R6,
    TCG_REG_R7,
};

static TCGReg tcg_target_call_oarg_reg(TCGCallReturnKind kind, int slot)
{
    tcg_debug_assert(kind == TCG_CALL_RET_NORMAL);
    tcg_debug_assert(slot >= 0 && slot < 128 / TCG_TARGET_REG_BITS);
    return TCG_REG_R0 + slot;
}

#ifdef CONFIG_DEBUG_TCG
static const char *const tcg_target_reg_names[TCG_TARGET_GP_REGS] = {
    "r00",
    "r01",
    "r02",
    "r03",
    "r04",
    "r05",
    "r06",
    "r07",
    "r08",
    "r09",
    "r10",
    "r11",
    "r12",
    "r13",
    "r14",
    "r15",
};
#endif

/*************************
 *  TCG Emitter Helpers  *
 *************************/

static bool patch_reloc(tcg_insn_unit *code_ptr, int type,
                        intptr_t value, intptr_t addend)
{
    /* tcg_out_reloc always uses the same type, addend. */
    tcg_debug_assert(type == sizeof(tcg_target_long));
    tcg_debug_assert(addend == 0);
    tcg_debug_assert(value != 0);
    tcg_patch64(code_ptr, value);
    return true;
}

/* Write value (native size). */
static void tcg_out_immediate(TCGContext *s, tcg_target_ulong v)
{
    tcg_out64(s, v);
}

/*
 * Where a goto_tb to the stream at addr continues: past the exit check a TB
 * starts with, if it has one, as the goto_tb gadgets make the check
 * themselves. The check is two stream words: a tb_exit_check gadget and its
 * branch target. Anything else, such as a TB without the check or a jump's
 * exit_tb, runs from the start.
 */
static uintptr_t tcti_goto_tb_entry(uintptr_t addr)
{
    const uint64_t *stream = (const uint64_t *)addr;

    if (stream[0] == (uintptr_t)gadget_tb_exit_check) {
        return addr + TCTI_EXIT_CHECK_SIZE;
    }
    return addr;
}

/*
 * Whether the TB being translated starts with tb_exit_check: whether it
 * makes gen_tb_start()'s exit check and counts no instructions. tb_entry()
 * in tcti-gadget-gen.py tests the same, and must change with this.
 */
static bool tcti_tb_has_exit_check(TCGContext *s)
{
    return s->exitreq_label && !(s->gen_tb->cflags & CF_USE_ICOUNT);
}

void tb_target_set_jmp_target(const TranslationBlock *tb, int n,
                              uintptr_t jmp_rx, uintptr_t jmp_rw)
{
    /* Get a pointer to our immediate, which exists after a single pointer. */
    uintptr_t immediate_addr = jmp_rw;
    uintptr_t addr = tcti_goto_tb_entry(tb->jmp_target_addr[n]);

    /* Patch it to be match our target address. */
    qatomic_set((uint64_t *)immediate_addr, addr);
}


/**
 * TCTI Emmiter Helpers
 */


/* Write gadget pointer. */
static void tcg_out_gadget(TCGContext *s, const void *gadget)
{
    tcg_out_immediate(s, (tcg_target_ulong)gadget);
}

/* Write gadget pointer, plus 64b immediate. */
static void tcg_out_imm64_gadget(TCGContext *s, const void *gadget, tcg_target_ulong immediate)
{
    tcg_out_gadget(s, gadget);
    tcg_out64(s, immediate);
}


/* Write gadget pointer (one register). */
static void tcg_out_unary_gadget(TCGContext *s, const void *gadget_base[TCG_TARGET_GP_REGS], unsigned reg0)
{
    tcg_out_gadget(s, gadget_base[reg0]);
}


/* Write gadget pointer (two registers). */
static void tcg_out_binary_gadget(TCGContext *s, const void *gadget_base[TCG_TARGET_GP_REGS][TCG_TARGET_GP_REGS], unsigned reg0, unsigned reg1)
{
    tcg_out_gadget(s, gadget_base[reg0][reg1]);
}


/*
 * Write gadget pointer (three registers, or two and an immediate). The tables
 * have an entry only for the registers that an operand can be in, so that their
 * dimensions differ.
 */
#define tcg_out_ternary_gadget(s, gadget_base, reg0, reg1, reg2)            \
    do {                                                                    \
        tcg_debug_assert((reg1) < ARRAY_SIZE((gadget_base)[0]));            \
        tcg_debug_assert((reg2) < ARRAY_SIZE((gadget_base)[0][0]));         \
        tcg_out_gadget(s, (gadget_base)[reg0][reg1][reg2]);                 \
    } while (0)

#define tcg_out_ternary_immediate_gadget  tcg_out_ternary_gadget

/***************************
 *  TCG Scalar Operations  *
 ***************************/

/*
 * The offsets from env that have gadgets of their own, which need not read an
 * immediate from the stream: small ones, multiples of 8, and small negative
 * ones.
 */
typedef const void *TCTIEnvGadgets[TCG_TARGET_GP_REGS]
                                  [TCTI_GADGET_IMMEDIATE_ARRAY_LEN];

/* Version of our LDST generator that defers to more optimized gadgets selectively. */
static void tcg_out_ldst_gadget_inner(TCGContext *s,
    const void *gadget_base[TCG_TARGET_GP_REGS][TCG_TARGET_GP_REGS],
    TCTIEnvGadgets gadget_pos_imm, TCTIEnvGadgets gadget_shifted_imm,
    TCTIEnvGadgets gadget_neg_imm,
    unsigned reg0, unsigned reg1, intptr_t offset)
{
    if (reg1 == TCG_AREG0) {
        if (offset < 0) {
            if (-offset < TCTI_GADGET_IMMEDIATE_ARRAY_LEN) {
                tcg_out_gadget(s, gadget_neg_imm[reg0][-offset]);
                return;
            }
        } else if (offset < TCTI_GADGET_IMMEDIATE_ARRAY_LEN) {
            tcg_out_gadget(s, gadget_pos_imm[reg0][offset]);
            return;
        } else if (!(offset & 7) &&
                   (offset >> 3) < TCTI_GADGET_IMMEDIATE_ARRAY_LEN) {
            tcg_out_gadget(s, gadget_shifted_imm[reg0][offset >> 3]);
            return;
        }
    }

    // Emit the general case immediate.
    tcg_out_binary_gadget(s, gadget_base, reg0, reg1);
    tcg_out64(s, offset);
}

/* Shorthand for the above, that prevents us from having to specify the name three times. */
#define tcg_out_ldst_gadget(s, name, a, b, c) \
    tcg_out_ldst_gadget_inner(s, name, \
        name ## _env_imm,  \
        name ## _env_sh8_imm,  \
        name ## _env_neg_imm, \
    a, b, c)



/* Write label. */
static void tcti_out_label(TCGContext *s, TCGLabel *label)
{
    if (label->has_value) {
        tcg_out64(s, label->u.value);
        tcg_debug_assert(label->u.value);
    } else {
        tcg_out_reloc(s, s->code_ptr, sizeof(tcg_target_ulong), label, 0);
        s->code_ptr += sizeof(tcg_target_ulong) / TCG_TARGET_INSN_UNIT_SIZE;
    }
}


/* Register to register move using ORR (shifted register with no shift). */
static void tcg_out_movr(TCGContext *s, TCGType ext, TCGReg rd, TCGReg rm)
{
    switch(ext) {
        case TCG_TYPE_I32:
            tcg_out_binary_gadget(s, gadget_mov_i32, rd, rm);
            break;

        case TCG_TYPE_I64:
            tcg_out_binary_gadget(s, gadget_mov_i64, rd, rm);
            break;

        default:
            g_assert_not_reached();

    }
}


static void tcti_note_env_arg(TCGContext *s, tcg_insn_unit *start,
                              TCGReg reg, intptr_t offset);
static void tcti_rewind(TCGContext *s, tcg_insn_unit *to);

/*
 * Whether a label is bound in (start, end]: a fusion that rewinds to start
 * would leave a branch to it pointing into the fused gadget's stream.
 */
static bool tcti_label_within(TCGContext *s, const tcg_insn_unit *start,
                              const tcg_insn_unit *end)
{
    TCGLabel *l;

    QSIMPLEQ_FOREACH(l, &s->labels, next) {
        if (l->has_value && l->u.value_ptr > start && l->u.value_ptr <= end) {
            return true;
        }
    }
    return false;
}

static bool tcg_out_mov(TCGContext *s, TCGType type, TCGReg ret, TCGReg arg)
{
    TCGReg w_ret = (ret - TCG_REG_V16);
    TCGReg w_arg = (arg - TCG_REG_V16);

    if (ret == arg) {
        return true;
    }

    switch (type) {
    case TCG_TYPE_I32:
    case TCG_TYPE_I64:

        // If this is a GP to GP register mov, issue our standard MOV.
        if (ret < 32 && arg < 32) {
            tcg_insn_unit *start = s->code_ptr;

            tcg_out_movr(s, type, ret, arg);
            if (type == TCG_TYPE_I64 && arg == TCG_AREG0) {
                tcti_note_env_arg(s, start, ret, 0);
            }
            break;
        } 
        // If this is a vector register to GP, issue a UMOV.
        else if (ret < 32) {
            void *gadget = (type == TCG_TYPE_I32) ? gadget_umov_s0 : gadget_umov_d0;
            tcg_out_binary_gadget(s, gadget, ret, w_arg);
            break;
        } 
        
        // If this is a GP to vector move, insert the vealue using INS.
        else if (arg < 32) {
            void *gadget = (type == TCG_TYPE_I32) ? gadget_ins_s0 : gadget_ins_d0;
            tcg_out_binary_gadget(s, gadget, w_ret, arg);
            break;
        }
        /* FALLTHRU */

    case TCG_TYPE_V64:
        tcg_debug_assert(ret >= 32 && arg >= 32);
        tcg_out_ternary_gadget(s, gadget_or_d, w_ret, w_arg, w_arg);
        break;

    case TCG_TYPE_V128:
        tcg_debug_assert(ret >= 32 && arg >= 32);
        tcg_out_ternary_gadget(s, gadget_or_q, w_ret, w_arg, w_arg);
        break;

    default:
        g_assert_not_reached();
    }
    return true;
}



/*
 * The last 32-bit constant put in a register, so that a store of it to env
 * straight after can join it in an sti32_env gadget. Per thread, as
 * translation is.
 */
static __thread struct {
    tcg_insn_unit *start, *end;
    TCGReg reg;
    uint32_t value;
} tcti_last_movi32;

static void tcg_out_movi_i32_gadget(TCGContext *s, TCGReg t0,
                                    tcg_target_long arg);

static void tcg_out_movi_i32(TCGContext *s, TCGReg t0, tcg_target_long arg)
{
    tcg_insn_unit *start = s->code_ptr;

    tcg_out_movi_i32_gadget(s, t0, arg);
    tcti_last_movi32.start = start;
    tcti_last_movi32.end = s->code_ptr;
    tcti_last_movi32.reg = t0;
    tcti_last_movi32.value = arg;
}

static void tcg_out_movi_i32_gadget(TCGContext *s, TCGReg t0,
                                    tcg_target_long arg)
{
    bool is_negative = (arg < 0);

    // We handle positive and negative gadgets separately, in order to allow for asymmetrical
    // collections of pre-made gadgets.
    if (!is_negative)
    {
        // More optimal case: we have a gadget that directly encodes the argument.
        if (arg < ARRAY_SIZE(gadget_movi_imm_i32[t0])) {
            tcg_out_gadget(s, gadget_movi_imm_i32[t0][arg]);
            return;
        }
    }

    // Emit the mov and its immediate.
    tcg_out_unary_gadget(s, gadget_movi_i32, t0);
    tcg_out64(s, arg); // TODO: make 32b?
}


static void tcg_out_movi_i64(TCGContext *s, TCGReg t0, tcg_target_long arg)
{
    uint8_t is_negative = arg < 0;

    // We handle positive and negative gadgets separately, in order to allow for asymmetrical
    // collections of pre-made gadgets.
    if (!is_negative)
    {
        // More optimal case: we have a gadget that directly encodes the argument.
        if (arg < ARRAY_SIZE(gadget_movi_imm_i64[t0])) {
            tcg_out_gadget(s, gadget_movi_imm_i64[t0][arg]);
            return;
        }
    }

    // TODO: optimize the negative case, too?

    // Less optimal case: emit the mov and its immediate.
    tcg_out_unary_gadget(s, gadget_movi_i64, t0);
    tcg_out64(s, arg);
}


/**
 * Generate an immediate-to-register MOV.
 */
static void tcg_out_movi(TCGContext *s, TCGType type, TCGReg t0, tcg_target_long arg)
{
    if (type == TCG_TYPE_I32) {
        tcg_out_movi_i32(s, t0, arg);
    } else {
        tcg_out_movi_i64(s, t0, arg);
    }
}

static void tcg_out_ext8s(TCGContext *s, TCGType type, TCGReg rd, TCGReg rs)
{
    if (type == TCG_TYPE_I32) {
        tcg_out_binary_gadget(s, gadget_ext8s_i32, rd, rs);
    } else {
        tcg_out_binary_gadget(s, gadget_ext8s_i64, rd, rs);
    }
}

static void tcg_out_ext8u(TCGContext *s, TCGReg rd, TCGReg rs)
{
    tcg_out_binary_gadget(s, gadget_ext8u, rd, rs);
}

static void tcg_out_ext16s(TCGContext *s, TCGType type, TCGReg rd, TCGReg rs)
{
    if (type == TCG_TYPE_I32) {
        tcg_out_binary_gadget(s, gadget_ext16s_i32, rd, rs);
    } else {
        tcg_out_binary_gadget(s, gadget_ext16s_i64, rd, rs);
    }
}

static void tcg_out_ext16u(TCGContext *s, TCGReg rd, TCGReg rs)
{
    tcg_out_binary_gadget(s, gadget_ext16u, rd, rs);
}

static void tcg_out_ext32s(TCGContext *s, TCGReg rd, TCGReg rs)
{
    tcg_out_binary_gadget(s, gadget_ext32s_i64, rd, rs);
}

static void tcg_out_ext32u(TCGContext *s, TCGReg rd, TCGReg rs)
{
    tcg_out_binary_gadget(s, gadget_ext32u_i64, rd, rs);
}

static void tcg_out_exts_i32_i64(TCGContext *s, TCGReg rd, TCGReg rs)
{
    tcg_out_ext32s(s, rd, rs);
}

static void tcg_out_extu_i32_i64(TCGContext *s, TCGReg rd, TCGReg rs)
{
    tcg_out_ext32u(s, rd, rs);
}

static void tcg_out_extrl_i64_i32(TCGContext *s, TCGReg rd, TCGReg rs)
{
    tcg_out_binary_gadget(s, gadget_extrl, rd, rs);
}

static bool tcg_out_xchg(TCGContext *s, TCGType type, TCGReg r1, TCGReg r2)
{
    return false;
}

static void tcg_out_addi_ptr(TCGContext *s, TCGReg rd, TCGReg rs,
                              tcg_target_long imm)
{
    /* This function is only used for passing structs by reference. */
    g_assert_not_reached();
}

/*
 * The gadgets just emitted that set an argument register to env plus a
 * constant (a mov from env, or an addi to it), for tcg_out_call() to fold
 * into a call_envN gadget. Each entry is contiguous with the one before;
 * anything else emitted in between restarts the log. Per thread, as
 * translation is.
 */
#define TCTI_ENV_ARGS 8

static __thread struct {
    int n;
    struct {
        tcg_insn_unit *start, *end;
        TCGReg reg;
        intptr_t offset;
    } e[TCTI_ENV_ARGS];
} tcti_env_args;

static void tcti_note_env_arg(TCGContext *s, tcg_insn_unit *start,
                              TCGReg reg, intptr_t offset)
{
    int n = tcti_env_args.n;

    if (reg >= TCTI_ENV_ARGS) {
        tcti_env_args.n = 0;
        return;
    }
    if (n == 0 || tcti_env_args.e[n - 1].end != start || n == TCTI_ENV_ARGS) {
        n = 0;
    }
    tcti_env_args.e[n].start = start;
    tcti_env_args.e[n].end = s->code_ptr;
    tcti_env_args.e[n].reg = reg;
    tcti_env_args.e[n].offset = offset;
    tcti_env_args.n = n + 1;
}

static const void *const tcti_call_env[TCTI_ENV_ARGS] = {
    gadget_call_env0, gadget_call_env1, gadget_call_env2, gadget_call_env3,
    gadget_call_env4, gadget_call_env5, gadget_call_env6, gadget_call_env7,
};

/*
 * The inline float gadgets (tcg/tcg-inline-fp.h), indexed [env][op][form]:
 * "_env" computes the arguments from env and stream offsets.
 */
#define TCTI_INLINE_FP_FORMS(prefix, op) {                                  \
    gadget_ ## prefix ## _ ## op ## _ps16, gadget_ ## prefix ## _ ## op ## _ps32, \
    gadget_ ## prefix ## _ ## op ## _pd16, gadget_ ## prefix ## _ ## op ## _pd32, \
    gadget_ ## prefix ## _ ## op ## _ss, gadget_ ## prefix ## _ ## op ## _sd, \
}
#define TCTI_INLINE_FP_OPS(prefix) {                                        \
    [TCG_INLINE_FP_ADD] = TCTI_INLINE_FP_FORMS(prefix, add),                \
    [TCG_INLINE_FP_SUB] = TCTI_INLINE_FP_FORMS(prefix, sub),                \
    [TCG_INLINE_FP_MUL] = TCTI_INLINE_FP_FORMS(prefix, mul),                \
    [TCG_INLINE_FP_DIV] = TCTI_INLINE_FP_FORMS(prefix, div),                \
    [TCG_INLINE_FP_MIN] = TCTI_INLINE_FP_FORMS(prefix, min),                \
    [TCG_INLINE_FP_MAX] = TCTI_INLINE_FP_FORMS(prefix, max),                \
}

static const void *const tcti_inline_fp[2][TCG_INLINE_FP_MAX + 1][6] = {
    TCTI_INLINE_FP_OPS(inline_fp), TCTI_INLINE_FP_OPS(inline_fp_env),
};

/* The form's index in tcti_inline_fp: ps16, ps32, pd16, pd32, ss, sd. */
static int tcti_inline_fp_form(const TCGInlineFP *fp)
{
    bool dbl = fp->esize == MO_64;

    switch (fp->bytes) {
    case 16:
        return dbl ? 2 : 0;
    case 32:
        return dbl ? 3 : 1;
    default:
        return dbl ? 5 : 4;
    }
}

#ifdef TCG_HAVE_RCG
/* The last rich op's gadget and where it is, for tcti_out_own_lookup(). */
static __thread struct {
    tcg_insn_unit *start, *end;
    const void *gadget;
} tcti_last_rich;

/*
 * An RCG gadget, for a whole guest instruction: its address, then the
 * operand words it loads first (rcg-gen.py's TctiHarness). Its slow paths
 * unwind from the stream position after the words.
 */
static void tcg_out_rich(TCGContext *s, const void *gadget,
                         const uint64_t *words, unsigned nb_words)
{
    tcti_last_rich.start = s->code_ptr;
    tcti_last_rich.gadget = gadget;
    tcg_out_gadget(s, gadget);
    for (unsigned i = 0; i < nb_words; i++) {
        tcg_out64(s, words[i]);
    }
    tcti_last_rich.end = s->code_ptr;
}

/*
 * The last rich_br emitted, for tcti_join_rich_br(): where its gadget
 * address is, where it ends (after the label), or NULL with no jumps
 * gadget, and where it branches to.
 */
static __thread struct {
    tcg_insn_unit *start, *end;
    RCGBranch br;
} tcti_last_rich_br;

/*
 * The same, then the label it branches to, as a brcond gadget takes it.
 * Notes it for tcti_join_rich_br().
 */
static void tcg_out_rich_br(TCGContext *s, const void *gadget,
                            const uint64_t *words, unsigned nb_words,
                            const RCGBranch *br)
{
    tcg_insn_unit *start = s->code_ptr;

    tcg_out_rich(s, gadget, words, nb_words);
    tcti_out_label(s, br->label);
    tcti_last_rich_br.start = start;
    tcti_last_rich_br.end = br->jumps ? s->code_ptr : NULL;
    tcti_last_rich_br.br = *br;
}
#endif

/*
 * The last lookup_tb gadget emitted, for tcg_out_goto_ptr(), specifying where
 * its gadget address is and where its stream ends.
 */
static __thread struct {
    tcg_insn_unit *start, *end;
} tcti_last_lookup;

/**
 * Generate a CALL.
 */
static void tcg_out_call(TCGContext *s, const tcg_insn_unit *func,
                         const TCGHelperInfo *info)
{
    const TCGInlineFP *fp = tcg_inline_fp(func);
    int n = tcti_env_args.n, first = -1, top = -1;
    intptr_t offset[TCTI_ENV_ARGS];
    unsigned seen = 0;

    /*
     * The gadget calls the helper on the host stack, so it would not find
     * arguments that TCG puts on ours.
     */
    for (unsigned i = 0; i < info->nr_in; i++) {
        tcg_debug_assert(info->in[i].arg_slot <
                         ARRAY_SIZE(tcg_target_call_iarg_regs));
    }

    /*
     * Walk back over the env-argument gadgets directly before this call,
     * for the longest run that sets exactly R0..Rtop, each once. The fused
     * gadget does the same writes, so folding them changes nothing else.
     */
    if (n && tcti_env_args.e[n - 1].end == s->code_ptr) {
        for (int i = n - 1; i >= 0; i--) {
            unsigned bit = 1u << tcti_env_args.e[i].reg;

            if ((seen & bit) ||
                (i < n - 1 &&
                 tcti_env_args.e[i].end != tcti_env_args.e[i + 1].start)) {
                break;
            }
            seen |= bit;
            offset[tcti_env_args.e[i].reg] = tcti_env_args.e[i].offset;
            if ((seen & (seen + 1)) == 0) {
                first = i;
                top = ctz32(~seen) - 1;
            }
        }
    }
    tcti_env_args.n = 0;

    if (first >= 0 &&
        tcti_label_within(s, tcti_env_args.e[first].start, s->code_ptr)) {
        first = -1;
    }

    /*
     * helper_lookup_tb_ptr(env): the lookup_tb gadget does its common case
     * itself (include/tcg/lookup-key.h), and calls it for the rest. It takes
     * env from x14, so the gadget that set R0 to env goes. The key's hash is
     * softmmu's, for 4 KiB guest pages: user mode hashes otherwise, so the
     * gadget would always miss. A target that does not describe its state
     * leaves pc_ofs 0. tcg_out_goto_ptr() may then turn the gadget into
     * lookup_tb_predict.
     */
    if (func == (const void *)helper_lookup_tb_ptr && tcg_use_softmmu &&
        tcg_lookup_key.pc_ofs && TARGET_PAGE_BITS == TCG_LOOKUP_PAGE_BITS) {
        if (first >= 0 && top == 0 && offset[0] == 0) {
            tcti_rewind(s, tcti_env_args.e[first].start);
        }
        tcti_last_lookup.start = s->code_ptr;
        tcg_out_gadget(s, tcg_lookup_key.pc32 ? gadget_lookup_tb32
                                              : gadget_lookup_tb);
        tcg_out64(s, (uintptr_t)func);
        tcg_out64(s, (uintptr_t)&tcg_lookup_key);
        tcti_last_lookup.end = s->code_ptr;
        return;
    }

    /*
     * A registered float helper: its gadget does the operation itself when
     * it can. With all four arguments env plus constants, it computes them
     * too, in place of the gadgets that did.
     */
    if (fp) {
        bool env = first >= 0 && top == 3;

        if (env) {
            tcti_rewind(s, tcti_env_args.e[first].start);
        }
        tcg_out_gadget(s, tcti_inline_fp[env][fp->op][tcti_inline_fp_form(fp)]);
        tcg_out64(s, (uintptr_t)func);
        if (env) {
            for (int r = 0; r <= top; r++) {
                tcg_out64(s, offset[r]);
            }
        }
        tcg_out64(s, fp->status_ofs);
        tcg_out64(s, fp->status_mask | (uint64_t)fp->status_want << 32);
        return;
    }

    if (first >= 0) {
        tcti_rewind(s, tcti_env_args.e[first].start);
        tcg_out_gadget(s, tcti_call_env[top]);
        tcg_out64(s, (uintptr_t)func);
        for (int r = 0; r <= top; r++) {
            tcg_out64(s, offset[r]);
        }
        return;
    }

    tcg_out_gadget(s, gadget_call);
    tcg_out64(s, (uintptr_t)func);
}

/*
 * The last load or store between a register and env emitted, so that the next
 * one, to the slot beside it, can join it in an ldp_env or stp_env
 * gadget: guest registers are adjacent in env, and are synced and reloaded
 * in runs. Per thread, as translation is.
 */
static __thread struct {
    tcg_insn_unit *start, *end;
    TCGType type;
    TCGReg reg;
    intptr_t offset;
    bool is_st;
} tcti_last_env_ldst;

/*
 * A load from env that an add or and of an immediate directly followed: if
 * the result is stored straight back to the same slot, the three become one
 * addi_env or andi_env gadget. Per thread, as translation is.
 */
static __thread struct {
    tcg_insn_unit *start, *end;
    TCGType type;
    const void *(*gadgets)[TCG_TARGET_GP_REGS];
    TCGReg dst, src;
    intptr_t offset;
    tcg_target_long imm;
} tcti_env_rmw;

/*
 * Called after an op dst = src op imm of type, emitted from start. The load
 * just before it, if any, joins it at once, in a gadget of ld_op; a store back
 * to the same slot can then join both, in one of gadgets
 * (tcti_out_env_ldst()).
 */
static void tcti_note_env_rmw(TCGContext *s, tcg_insn_unit *start,
                              TCGType type,
                              const void *(*ld_op)[TCG_TARGET_GP_REGS],
                              const void *(*gadgets)[TCG_TARGET_GP_REGS],
                              TCGReg dst, TCGReg src, tcg_target_long imm)
{
    typeof(tcti_last_env_ldst) *ld = &tcti_last_env_ldst;

    tcti_env_rmw.end = NULL;
    if (ld->end == start && !ld->is_st && ld->type == type &&
        ld->reg == src) {
        tcg_insn_unit *ld_start = ld->start;
        intptr_t offset = ld->offset;

        if (!tcti_label_within(s, ld_start, start)) {
            tcti_rewind(s, ld_start);
            tcg_out_gadget(s, ld_op[dst][src]);
            tcg_out64(s, offset);
            tcg_out64(s, imm);
        }
        tcti_env_rmw.start = ld_start;
        tcti_env_rmw.end = s->code_ptr;
        tcti_env_rmw.type = type;
        tcti_env_rmw.gadgets = gadgets;
        tcti_env_rmw.dst = dst;
        tcti_env_rmw.src = src;
        tcti_env_rmw.offset = offset;
        tcti_env_rmw.imm = imm;
    }
}

/* The last zero put in a whole vector register, for tcg_out_vec_op(). */
static __thread struct {
    tcg_insn_unit *start, *end;
    TCGReg reg;
} tcti_last_zero_q;

static void set_temp_val_nonreg(TCGContext *s, TCGTemp *ts, TCGTempVal type);

/*
 * Whether a store may go without the zero just put in reg: TCG has freed reg
 * (the zero dies at the store), or reg holds TCG's zero constant, which goes
 * back to being a constant, put in a register again where next used.
 */
static bool tcti_drop_zero_q(TCGContext *s, TCGReg reg)
{
    TCGTemp *ts = s->reg_to_temp[reg];

    if (ts == NULL) {
        return true;
    }
    if (ts->kind == TEMP_CONST && ts->val == 0) {
        set_temp_val_nonreg(s, ts, TEMP_VAL_CONST);
        return true;
    }
    return false;
}

/* The last addi_env or addi32_env, for tcg_out_goto_tb() to join. */
static __thread struct {
    tcg_insn_unit *start, *end;
    TCGType type;
    intptr_t offset;
    tcg_target_long imm;
} tcti_last_addi_env;

/*
 * The last 32-bit constant stored to env, x86's cc_op as a TB leaves, for
 * tcg_out_goto_tb() to join with an addi_env after it. word is sti32_env's
 * stream word.
 */
static __thread struct {
    tcg_insn_unit *start, *end;
    uint64_t word;
} tcti_last_sti32;

/* Forget all of the above but tcti_last_sti32, so that nothing joins them. */
static void tcti_forget_notes(void)
{
    tcti_env_args.n = 0;
    tcti_last_env_ldst.end = NULL;
    tcti_env_rmw.end = NULL;
    tcti_last_movi32.end = NULL;
    tcti_last_addi_env.end = NULL;
    tcti_last_zero_q.end = NULL;
    tcti_last_lookup.end = NULL;
}

/*
 * Every fusion moves code_ptr back to the start of what it replaces. A note
 * of something emitted before could then match code_ptr by chance, so each
 * rewind forgets them all; fusing is never needed for correctness. A 32-bit
 * constant stored just before the rewound code stays: what it notes is
 * untouched, and the addi_env that a goto_tb joins it with is itself made
 * by rewinding. So does a rich_br that ends at or before it, for the same
 * reason.
 */
static void tcti_rewind(TCGContext *s, tcg_insn_unit *to)
{
    if (tcti_last_sti32.end != to) {
        tcti_last_sti32.end = NULL;
    }
#ifdef TCG_HAVE_RCG
    if (tcti_last_rich_br.end > to) {
        tcti_last_rich_br.end = NULL;
    }
    if (tcti_last_rich.end > to) {
        tcti_last_rich.end = NULL;
    }
#endif
    s->code_ptr = to;
    tcti_forget_notes();
}

/*
 * Write sti32_env's stream word, for a store of a 32-bit constant to env
 * whose gadget was emitted from start, and note the store.
 */
static void tcti_note_sti32(TCGContext *s, tcg_insn_unit *start, uint64_t word)
{
    tcg_out64(s, word);
    tcti_last_sti32.start = start;
    tcti_last_sti32.end = s->code_ptr;
    tcti_last_sti32.word = word;
}

/*
 * Emit a load or store of reg, of type I32 or I64, at env + offset, joining it
 * to the one just before if that was the same kind to the neighbouring slot.
 */
static void tcti_out_env_ldst(TCGContext *s, bool is_st, TCGType type,
                              TCGReg reg, intptr_t offset)
{
    typeof(tcti_last_env_ldst) *last = &tcti_last_env_ldst;
    typeof(tcti_env_rmw) *rmw = &tcti_env_rmw;
    tcg_insn_unit *start = s->code_ptr;
    int size = tcg_type_size(type);

    if (is_st && rmw->end == s->code_ptr && rmw->type == type &&
        rmw->dst == reg && rmw->offset == offset &&
        !tcti_label_within(s, rmw->start, s->code_ptr)) {
        TCGReg dst = rmw->dst, src = rmw->src;
        const void *(*gadgets)[TCG_TARGET_GP_REGS] = rmw->gadgets;
        tcg_target_long imm = rmw->imm;
        tcg_insn_unit *rmw_start = rmw->start;

        tcti_rewind(s, rmw_start);
        tcg_out_gadget(s, gadgets[dst][src]);
        tcg_out64(s, offset);
        tcg_out64(s, imm);
        if (gadgets == gadget_addi_env || gadgets == gadget_addi32_env) {
            tcti_last_addi_env.start = rmw_start;
            tcti_last_addi_env.end = s->code_ptr;
            tcti_last_addi_env.type = type;
            tcti_last_addi_env.offset = offset;
            tcti_last_addi_env.imm = imm;
        }
        return;
    }
    if (last->end == s->code_ptr && last->is_st == is_st &&
        last->type == type &&
        (last->offset + size == offset || offset + size == last->offset) &&
        (is_st || last->reg != reg) &&
        !tcti_label_within(s, last->start, s->code_ptr)) {
        bool up = last->offset < offset;
        TCGReg lo = up ? last->reg : reg, hi = up ? reg : last->reg;
        intptr_t lo_offset = up ? last->offset : offset;
        const void *(*pair)[TCG_TARGET_GP_REGS] =
            type == TCG_TYPE_I32
            ? (is_st ? gadget_stp32_env : gadget_ldp32_env)
            : (is_st ? gadget_stp_env : gadget_ldp_env);

        tcti_rewind(s, last->start);    /* and a pair takes no third */
        tcg_out_gadget(s, pair[lo][hi]);
        tcg_out64(s, lo_offset);
        return;
    }
    /* tcg_out_ldst_gadget() pastes the gadget's name: one call each. */
    if (type == TCG_TYPE_I32 && is_st) {
        tcg_out_ldst_gadget(s, gadget_st_i32, reg, TCG_AREG0, offset);
    } else if (type == TCG_TYPE_I32) {
        tcg_out_ldst_gadget(s, gadget_ld32u, reg, TCG_AREG0, offset);
    } else if (is_st) {
        tcg_out_ldst_gadget(s, gadget_st_i64, reg, TCG_AREG0, offset);
    } else {
        tcg_out_ldst_gadget(s, gadget_ld_i64, reg, TCG_AREG0, offset);
    }
    last->start = start;
    last->end = s->code_ptr;
    last->type = type;
    last->reg = reg;
    last->offset = offset;
    last->is_st = is_st;
}

/**
 * Generates LD instructions.
 */
static void tcg_out_ld(TCGContext *s, TCGType type, TCGReg ret, TCGReg arg1,
                       intptr_t arg2)
{
    // The register allocator also moves values between vectors and memory, and it
    // may keep integers in vector registers.
    if (ret >= TCG_REG_V0) {
        TCGReg w_ret = ret - TCG_REG_V16;

        switch (type) {
        case TCG_TYPE_I32:
            tcg_out_binary_gadget(s, gadget_ldr_s, w_ret, arg1);
            break;
        case TCG_TYPE_I64:
        case TCG_TYPE_V64:
            tcg_out_binary_gadget(s, gadget_ldr_d, w_ret, arg1);
            break;
        case TCG_TYPE_V128:
            tcg_out_binary_gadget(s, gadget_ldr_q, w_ret, arg1);
            break;
        default:
            g_assert_not_reached();
        }
        tcg_out64(s, arg2);
        return;
    }

    if (arg1 == TCG_AREG0) {
        tcti_out_env_ldst(s, false, type, ret, arg2);
        return;
    }
    if (type == TCG_TYPE_I32) {
        tcg_out_ldst_gadget(s, gadget_ld32u, ret, arg1, arg2);
    } else {
        tcg_out_ldst_gadget(s, gadget_ld_i64, ret, arg1, arg2);
    }
}

/**
 * Generates ST instructions.
 */
static void tcg_out_st(TCGContext *s, TCGType type, TCGReg arg, TCGReg arg1,
                       intptr_t arg2)
{
    if (arg >= TCG_REG_V0) {
        TCGReg w_arg = arg - TCG_REG_V16;

        switch (type) {
        case TCG_TYPE_I32:
            tcg_out_binary_gadget(s, gadget_str_s, w_arg, arg1);
            break;
        case TCG_TYPE_I64:
        case TCG_TYPE_V64:
            tcg_out_binary_gadget(s, gadget_str_d, w_arg, arg1);
            break;
        case TCG_TYPE_V128:
            tcg_out_binary_gadget(s, gadget_str_q, w_arg, arg1);
            break;
        default:
            g_assert_not_reached();
        }
        tcg_out64(s, arg2);
        return;
    }

    if (type == TCG_TYPE_I32 && arg1 == TCG_AREG0 &&
        tcti_last_movi32.end == s->code_ptr && tcti_last_movi32.reg == arg &&
        arg2 == (int32_t)arg2 &&
        !tcti_label_within(s, tcti_last_movi32.start, s->code_ptr)) {
        uint32_t value = tcti_last_movi32.value;
        tcg_insn_unit *start = tcti_last_movi32.start;

        tcti_rewind(s, start);
        tcg_out_unary_gadget(s, gadget_movi_st32_env, arg);
        tcti_note_sti32(s, start, value | (uint64_t)arg2 << 32);
        return;
    }
    if (arg1 == TCG_AREG0) {
        tcti_out_env_ldst(s, true, type, arg, arg2);
        return;
    }
    if (type == TCG_TYPE_I32) {
        tcg_out_ldst_gadget(s, gadget_st_i32, arg, arg1, arg2);
    } else {
        tcg_out_ldst_gadget(s, gadget_st_i64, arg, arg1, arg2);
    }
}

/* Constants stored to env, as x86's cc_op is when a TB leaves. */
static inline bool tcg_out_sti(TCGContext *s, TCGType type, TCGArg val,
                               TCGReg base, intptr_t ofs)
{
    tcg_insn_unit *start = s->code_ptr;

    if (base != TCG_AREG0 || ofs != (int32_t)ofs) {
        return false;
    }
    switch (type) {
    case TCG_TYPE_I32:
        tcg_out_gadget(s, gadget_sti32_env);
        tcti_note_sti32(s, start, (uint32_t)val | (uint64_t)ofs << 32);
        return true;
    case TCG_TYPE_I64:
        tcg_out_gadget(s, gadget_sti64_env);
        tcg_out64(s, ofs);
        tcg_out64(s, val);
        return true;
    default:
        return false;
    }
}

static void tcg_out_exit_tb(TCGContext *s, uintptr_t arg)
{
    // Emit a simple gadget with a known return code.
    tcg_out_imm64_gadget(s, gadget_exit_tb, arg);
}

#ifdef TCG_HAVE_RCG
/*
 * gadget, one that a goto_tb is part of, has just been written at start. If
 * the last rich_br branches here, the code after it starts with one too, and
 * it is the one that its jumps gadget is for, swap that in, which does the
 * work of all three. The two gadgets stay: the jumps gadget skips their
 * addresses and reads their words, and goto_tb patching still writes to them.
 */
static void tcti_join_rich_br(TCGContext *s, tcg_insn_unit *start,
                              const void *gadget)
{
    static const void *const starts[] = {
        [RCG_JUMPS_ADDI_GOTO_TB] = gadget_addi_env_goto_tb,
        [RCG_JUMPS_ADDI32_GOTO_TB] = gadget_addi32_env_goto_tb,
        [RCG_JUMPS_GOTO_TB] = gadget_goto_tb,
    };
    typeof(tcti_last_rich_br) *last = &tcti_last_rich_br;

    if (last->end && last->br.label->has_value &&
        last->br.label->u.value_ptr == start &&
        starts[last->br.start] == gadget &&
        *(uint64_t *)last->end == (uintptr_t)gadget) {
        *(uint64_t *)last->start = (uintptr_t)last->br.jumps;
        last->end = NULL;
        trace_rcg_jumps(last->br.jumps);
    }
}
#endif

static void tcg_out_goto_tb(TCGContext *s, int which)
{
    typeof(tcti_last_addi_env) *add = &tcti_last_addi_env;

    /*
     * If we're using a direct jump, we'll emit a "relocation" that can be usd
     * to patch our gadget stream with the target address, later.
     */

    /*
     * Emit our gadget: as one with the addi_env just before, if there is one,
     * and with the 32-bit constant stored before that, if there is one.
     * Registers are all dead here, so a movi_st32_env's write to one can go.
     */
    if (add->end == s->code_ptr &&
        !tcti_label_within(s, add->start, s->code_ptr)) {
        typeof(tcti_last_sti32) *sti = &tcti_last_sti32;
        bool i32 = add->type == TCG_TYPE_I32;
        intptr_t offset = add->offset;
        tcg_target_long imm = add->imm;

        if (sti->end == add->start &&
            !tcti_label_within(s, sti->start, s->code_ptr)) {
            uint64_t word = sti->word;

            tcti_rewind(s, sti->start);
            tcg_out_gadget(s, i32 ? gadget_sti32_addi32_env_goto_tb
                                  : gadget_sti32_addi_env_goto_tb);
            tcg_out64(s, word);
        } else {
            const void *gadget = i32 ? gadget_addi32_env_goto_tb
                                     : gadget_addi_env_goto_tb;

            tcti_rewind(s, add->start);
            tcg_out_gadget(s, gadget);
#ifdef TCG_HAVE_RCG
            tcti_join_rich_br(s, add->start, gadget);
#endif
        }
        tcg_out64(s, offset);
        tcg_out64(s, imm);
    } else {
        tcg_insn_unit *start = s->code_ptr;

        tcg_out_gadget(s, gadget_goto_tb);
#ifdef TCG_HAVE_RCG
        tcti_join_rich_br(s, start, gadget_goto_tb);
#endif
    }

    /*
     * Place our current instruction into our "relocation table", so it can be
     * patched once we know where the branch will target...
     *
     * tb_target_set_jmp_target patches the word with one 8-byte store, which is
     * only atomic if it is aligned.
     */
    tcg_debug_assert(QEMU_PTR_IS_ALIGNED(s->code_ptr, sizeof(uint64_t)));
    s->gen_tb->jmp_insn_offset[which] = tcg_current_code_size(s);

    /* ... and emit our relocation. */
    tcg_out64(s, which);

    set_jmp_reset_offset(s, which);
}

#ifdef TCG_HAVE_RCG
/*
 * Put a gadget of the target's own in place of the last lookup_tb, and of the
 * rich op before it if there is one that does both.
 */
static bool tcti_out_own_lookup(TCGContext *s)
{
    tcg_insn_unit *start = tcti_last_lookup.start;
    const void *gadget = NULL;

    for (int i = 0; i < TCG_LOOKUP_NB_OWN; i++) {
        const void *after = tcg_lookup_key.own[i].after;

        if (!after && !gadget) {
            gadget = tcg_lookup_key.own[i].gadget;
        } else if (after && tcti_last_rich.end == tcti_last_lookup.start &&
                   tcti_last_rich.gadget == after &&
                   !tcti_label_within(s, tcti_last_rich.start, s->code_ptr)) {
            gadget = tcg_lookup_key.own[i].gadget;
            start = tcti_last_rich.start;
        }
    }
    if (!gadget) {
        return false;
    }
    trace_rcg_jumps(gadget);
    tcti_rewind(s, start);
    /* rcg.py's LOOKUP_WORDS; the last is for the gadget to write. */
    tcg_out_gadget(s, gadget);
    tcg_out64(s, (uintptr_t)helper_lookup_tb_ptr);
    tcg_out64(s, (uintptr_t)tcg_lookup_key.loglevel);
    tcg_out64(s, tcg_lookup_key.log_mask);
    tcg_out64(s, 0);
    tcti_last_lookup.end = NULL;
    return true;
}
#endif

/*
 * Continue with the gadget stream at a0 without leaving it: the next TB's,
 * or tcg_code_gen_epilogue's, which exits to the main loop.
 */
static void tcg_out_goto_ptr(TCGContext *s, TCGReg a0)
{
    /*
     * A goto_ptr on R0 straight after a lookup_tb gadget: lookup_tb_predict
     * does the work of both, so it takes the lookup's place, with one more word
     * after the key's address: the code its last jump-cache hit found or 0
     * until one does. TCTI's code buffer is never split, so the gadget can
     * write the word through the stream pointer.
     */
    if (a0 == TCG_REG_R0 && tcti_last_lookup.end == s->code_ptr &&
        !tcti_label_within(s, tcti_last_lookup.start, s->code_ptr)) {
        tcg_debug_assert(!tcg_splitwx_diff);
#ifdef TCG_HAVE_RCG
        if (tcti_out_own_lookup(s)) {
            return;
        }
#endif
        *(uint64_t *)tcti_last_lookup.start =
            (uintptr_t)(tcg_lookup_key.pc32 ? gadget_lookup_tb32_predict
                                            : gadget_lookup_tb_predict);
        tcg_out64(s, 0);
        tcti_last_lookup.end = NULL;
        return;
    }
    tcg_out_unary_gadget(s, gadget_goto_ptr, a0);
}

/* Simple branch. */
static void tcg_out_br(TCGContext *s, TCGLabel *l)
{
    tcg_out_gadget(s, gadget_br);
    tcti_out_label(s, l);
}

/* Memory barriers. */
static void tcg_out_mb(TCGContext *s, unsigned a0)
{
    static void * const sync[] = {
        [0 ... TCG_MO_ALL]            = gadget_mb_all,
        [TCG_MO_ST_ST]                = gadget_mb_st,
        [TCG_MO_LD_LD]                = gadget_mb_ld,
        [TCG_MO_LD_ST]                = gadget_mb_ld,
        [TCG_MO_LD_ST | TCG_MO_LD_LD] = gadget_mb_ld,
    };
    tcg_out_gadget(s, sync[a0 & TCG_MO_ALL]);
}

/**
 * Operations with one gadget for each type.
 */

#define TCTI_BINARY_OP(op, gadget) \
    static void tgen_ ## op(TCGContext *s, TCGType type, \
                            TCGReg a0, TCGReg a1, TCGReg a2) \
    { \
        if (type == TCG_TYPE_I32) { \
            tcg_out_ternary_gadget(s, gadget_ ## gadget ## _i32, a0, a1, a2); \
        } else { \
            tcg_out_ternary_gadget(s, gadget_ ## gadget ## _i64, a0, a1, a2); \
        } \
    }

#define TCTI_OUTOP_RRR(kind, op) \
    static const kind outop_ ## op = { \
        .base.static_constraint = C_O1_I2(r, r, r), \
        .out_rrr = tgen_ ## op, \
    }

#define TCTI_OUTOP_BINARY(op, gadget) \
    TCTI_BINARY_OP(op, gadget) \
    TCTI_OUTOP_RRR(TCGOutOpBinary, op)

/*
 * The same, where the second operand may also be a constant: the gadget
 * takes it from the stream, so it costs no movi (and no register).
 */
#define TCTI_OUTOP_BINARY_I(op, gadget, gadgeti) \
    TCTI_BINARY_OP(op, gadget) \
    static void tgen_ ## op ## i(TCGContext *s, TCGType type, \
                                 TCGReg a0, TCGReg a1, tcg_target_long a2) \
    { \
        tcg_insn_unit *start = s->code_ptr; \
        if (type == TCG_TYPE_I32) { \
            tcg_out_binary_gadget(s, gadget_ ## gadgeti ## _i32, a0, a1); \
        } else { \
            tcg_out_binary_gadget(s, gadget_ ## gadgeti ## _i64, a0, a1); \
        } \
        tcg_out64(s, a2); \
        tcti_note_imm_op(s, start, type, gadget_ ## gadgeti ## _i64, a0, a1, \
                         a2); \
    } \
    static const TCGOutOpBinary outop_ ## op = { \
        .base.static_constraint = C_O1_I2(r, r, ri), \
        .out_rrr = tgen_ ## op, \
        .out_rri = tgen_ ## op ## i, \
    }

/*
 * Note an op a0 = a1 op a2 of type emitted from start, for what may join it.
 * gadget is what it is for I64.
 */
static void tcti_note_imm_op(TCGContext *s, tcg_insn_unit *start, TCGType type,
                             const void *(*gadget)[TCG_TARGET_GP_REGS],
                             TCGReg a0, TCGReg a1, tcg_target_long a2)
{
    bool i32 = type == TCG_TYPE_I32;

    if (gadget == gadget_addi_i64) {
        if (!i32 && a1 == TCG_AREG0) {
            tcti_note_env_arg(s, start, a0, a2);
        }
        tcti_note_env_rmw(s, start, type,
                          i32 ? gadget_ld_addi32_env : gadget_ld_addi_env,
                          i32 ? gadget_addi32_env : gadget_addi_env,
                          a0, a1, a2);
    } else if (gadget == gadget_andi_i64) {
        tcti_note_env_rmw(s, start, type,
                          i32 ? gadget_ld_andi32_env : gadget_ld_andi_env,
                          i32 ? gadget_andi32_env : gadget_andi_env,
                          a0, a1, a2);
    }
}

TCTI_OUTOP_BINARY_I(add, add, addi);
TCTI_OUTOP_BINARY(mul,  mul);
TCTI_OUTOP_BINARY(divs, div);
TCTI_OUTOP_BINARY(divu, divu);
TCTI_OUTOP_BINARY(rems, rem);
TCTI_OUTOP_BINARY(remu, remu);
TCTI_OUTOP_BINARY_I(and, and, andi);
TCTI_OUTOP_BINARY(andc, andc);
TCTI_OUTOP_BINARY_I(or, or, ori);
TCTI_OUTOP_BINARY(orc,  orc);
TCTI_OUTOP_BINARY_I(xor, xor, xori);
TCTI_OUTOP_BINARY(eqv,  eqv);
TCTI_OUTOP_BINARY(nand, nand);
TCTI_OUTOP_BINARY(nor,  nor);
TCTI_OUTOP_BINARY_I(shl, shl, shli);
TCTI_OUTOP_BINARY_I(shr, shr, shri);
TCTI_OUTOP_BINARY_I(sar, sar, sari);
TCTI_OUTOP_BINARY(rotl, rotl);
TCTI_OUTOP_BINARY(rotr, rotr);
TCTI_OUTOP_BINARY(clz,  clz);
TCTI_OUTOP_BINARY(ctz,  ctz);

TCTI_BINARY_OP(sub, sub)
TCTI_OUTOP_RRR(TCGOutOpSubtract, sub);

/* The upper half of a product, for which 32-bit code multiplies in 64 bits. */
static TCGConstraintSetIndex cset_mulh(TCGType type, unsigned flags)
{
    return type == TCG_TYPE_I64 ? C_O1_I2(r, r, r) : C_NotImplemented;
}

#define TCTI_OUTOP_MULH(op) \
    static void tgen_ ## op(TCGContext *s, TCGType type, \
                            TCGReg a0, TCGReg a1, TCGReg a2) \
    { \
        tcg_out_ternary_gadget(s, gadget_ ## op, a0, a1, a2); \
    } \
    static const TCGOutOpBinary outop_ ## op = { \
        .base.static_constraint = C_Dynamic, \
        .base.dynamic_constraint = cset_mulh, \
        .out_rrr = tgen_ ## op, \
    }

TCTI_OUTOP_MULH(mulsh);
TCTI_OUTOP_MULH(muluh);

/**
 * Arithmetic with carry.
 *
 * The carry lives in the host flags from one gadget to the next. That's fine:
 * the only gadgets that TCG emits in between are moves, loads and stores of
 * registers, and none of these touch the flags. As on any AArch64 host, the
 * flag is the inverse of a borrow.
 */
TCTI_OUTOP_BINARY(addco,  addco);
TCTI_OUTOP_BINARY(addcio, addcio);

TCTI_BINARY_OP(addci, addci)
TCTI_OUTOP_RRR(TCGOutOpAddSubCarry, addci);
TCTI_BINARY_OP(subbo, subbo)
TCTI_OUTOP_RRR(TCGOutOpAddSubCarry, subbo);
TCTI_BINARY_OP(subbi, subbi)
TCTI_OUTOP_RRR(TCGOutOpAddSubCarry, subbi);
TCTI_BINARY_OP(subbio, subbio)
TCTI_OUTOP_RRR(TCGOutOpAddSubCarry, subbio);

static void tcg_out_set_carry(TCGContext *s)
{
    tcg_out_gadget(s, gadget_set_carry);
}

static void tcg_out_set_borrow(TCGContext *s)
{
    tcg_out_gadget(s, gadget_clear_carry);
}

/**
 * Unary operations.
 */

static void tgen_neg(TCGContext *s, TCGType type, TCGReg a0, TCGReg a1)
{
    if (type == TCG_TYPE_I32) {
        tcg_out_binary_gadget(s, gadget_neg_i32, a0, a1);
    } else {
        tcg_out_binary_gadget(s, gadget_neg_i64, a0, a1);
    }
}

static const TCGOutOpUnary outop_neg = {
    .base.static_constraint = C_O1_I1(r, r),
    .out_rr = tgen_neg,
};

static void tgen_not(TCGContext *s, TCGType type, TCGReg a0, TCGReg a1)
{
    if (type == TCG_TYPE_I32) {
        tcg_out_binary_gadget(s, gadget_not_i32, a0, a1);
    } else {
        tcg_out_binary_gadget(s, gadget_not_i64, a0, a1);
    }
}

static const TCGOutOpUnary outop_not = {
    .base.static_constraint = C_O1_I1(r, r),
    .out_rr = tgen_not,
};

static void tgen_extrh_i64_i32(TCGContext *s, TCGType type, TCGReg a0, TCGReg a1)
{
    tcg_out_binary_gadget(s, gadget_extrh, a0, a1);
}

static const TCGOutOpUnary outop_extrh_i64_i32 = {
    .base.static_constraint = C_O1_I1(r, r),
    .out_rr = tgen_extrh_i64_i32,
};

/* We always zero-extend the output, which is fine if nobody asked for it. */
static void tgen_bswap16(TCGContext *s, TCGType type,
                         TCGReg a0, TCGReg a1, unsigned flags)
{
    if (flags & TCG_BSWAP_OS) {
        tcg_out_binary_gadget(s, gadget_bswap16s, a0, a1);
    } else {
        tcg_out_binary_gadget(s, gadget_bswap16, a0, a1);
    }
}

static const TCGOutOpBswap outop_bswap16 = {
    .base.static_constraint = C_O1_I1(r, r),
    .out_rr = tgen_bswap16,
};

static void tgen_bswap32(TCGContext *s, TCGType type,
                         TCGReg a0, TCGReg a1, unsigned flags)
{
    if (flags & TCG_BSWAP_OS) {
        tcg_out_binary_gadget(s, gadget_bswap32s, a0, a1);
    } else {
        tcg_out_binary_gadget(s, gadget_bswap32, a0, a1);
    }
}

static const TCGOutOpBswap outop_bswap32 = {
    .base.static_constraint = C_O1_I1(r, r),
    .out_rr = tgen_bswap32,
};

static void tgen_bswap64(TCGContext *s, TCGType type, TCGReg a0, TCGReg a1)
{
    tcg_out_binary_gadget(s, gadget_bswap64, a0, a1);
}

static const TCGOutOpUnary outop_bswap64 = {
    .base.static_constraint = C_O1_I1(r, r),
    .out_rr = tgen_bswap64,
};

static void tgen_revbit32(TCGContext *s, TCGType type,
                          TCGReg a0, TCGReg a1, unsigned flags)
{
    if (flags & TCG_BSWAP_OS) {
        tcg_out_binary_gadget(s, gadget_revbit32s, a0, a1);
    } else {
        tcg_out_binary_gadget(s, gadget_revbit32, a0, a1);
    }
}

static const TCGOutOpBswap outop_revbit32 = {
    .base.static_constraint = C_O1_I1(r, r),
    .out_rr = tgen_revbit32,
};

static void tgen_revbit64(TCGContext *s, TCGType type, TCGReg a0, TCGReg a1)
{
    tcg_out_binary_gadget(s, gadget_revbit64, a0, a1);
}

static const TCGOutOpUnary outop_revbit64 = {
    .base.static_constraint = C_O1_I1(r, r),
    .out_rr = tgen_revbit64,
};

/**
 * Bitfields.
 */

static void tgen_extract(TCGContext *s, TCGType type, TCGReg a0, TCGReg a1,
                         unsigned ofs, unsigned len)
{
    if (ofs == 0) {
        // Zero extension is common, and it doesn't need immediates.
        switch (len) {
        case 8:
            tcg_out_ext8u(s, a0, a1);
            return;
        case 16:
            tcg_out_ext16u(s, a0, a1);
            return;
        case 32:
            tcg_out_ext32u(s, a0, a1);
            return;
        }
    }

    // Shift the field to the top, and then to the bottom.
    tcg_out_binary_gadget(s, gadget_extract, a0, a1);
    tcg_out64(s, 64 - ofs - len);
    tcg_out64(s, 64 - len);
}

static const TCGOutOpExtract outop_extract = {
    .base.static_constraint = C_O1_I1(r, r),
    .out_rr = tgen_extract,
};

static void tgen_sextract(TCGContext *s, TCGType type, TCGReg a0, TCGReg a1,
                          unsigned ofs, unsigned len)
{
    if (ofs == 0) {
        switch (len) {
        case 8:
            tcg_out_ext8s(s, type, a0, a1);
            return;
        case 16:
            tcg_out_ext16s(s, type, a0, a1);
            return;
        case 32:
            tcg_out_ext32s(s, a0, a1);
            return;
        }
    }

    tcg_out_binary_gadget(s, gadget_sextract, a0, a1);
    tcg_out64(s, 64 - ofs - len);
    tcg_out64(s, 64 - len);
}

static const TCGOutOpExtract outop_sextract = {
    .base.static_constraint = C_O1_I1(r, r),
    .out_rr = tgen_sextract,
};

static void tgen_deposit(TCGContext *s, TCGType type, TCGReg a0, TCGReg a1,
                         TCGReg a2, unsigned ofs, unsigned len)
{
    tcg_debug_assert(a0 == a1);
    tcg_out_binary_gadget(s, gadget_deposit, a0, a2);
    tcg_out64(s, MAKE_64BIT_MASK(ofs, len));
    tcg_out64(s, ofs);
}

static const TCGOutOpDeposit outop_deposit = {
    .base.static_constraint = C_O1_I2(r, 0, r),
    .out_rrr = tgen_deposit,
};

/**
 * Comparisons.
 */

/* Pick the gadget for a condition, out of a set with one for each condition. */
#define TCTI_SELECT_CONDITION(variable, name, cond) \
    switch (cond) { \
    case TCG_COND_EQ:  variable = name ## _eq; break; \
    case TCG_COND_NE:  variable = name ## _ne; break; \
    case TCG_COND_LT:  variable = name ## _lt; break; \
    case TCG_COND_GE:  variable = name ## _ge; break; \
    case TCG_COND_LE:  variable = name ## _le; break; \
    case TCG_COND_GT:  variable = name ## _gt; break; \
    case TCG_COND_LTU: variable = name ## _lo; break; \
    case TCG_COND_GEU: variable = name ## _hs; break; \
    case TCG_COND_LEU: variable = name ## _ls; break; \
    case TCG_COND_GTU: variable = name ## _hi; break; \
    default: \
        g_assert_not_reached(); \
    }

static void tgen_brcond(TCGContext *s, TCGType type, TCGCond cond,
                        TCGReg a1, TCGReg a2, TCGLabel *label)
{
    static uint8_t last_brcond;
    unsigned copy;
    const void *(*gadget)[TCTI_ALLOCATABLE_REGS][TCTI_ALLOCATABLE_REGS];

    if (type == TCG_TYPE_I32) {
        TCTI_SELECT_CONDITION(gadget, gadget_brcond_i32, cond);
    } else {
        TCTI_SELECT_CONDITION(gadget, gadget_brcond_i64, cond);
    }

    // We'll select the which branch to used based on a cycling counter.
    // This means we'll pick one of 16 identical brconds. Spreading this out
    // helps the processor's branch prediction be less "squished", as not every
    // branch is going throuh the same instruction. vCPU threads share it, but
    // it's no problem if they pick the same one.
    copy = qatomic_read(&last_brcond) % TCG_TARGET_GP_REGS;
    qatomic_set(&last_brcond, copy + 1);
    tcg_out_ternary_gadget(s, gadget, copy, a1, a2);

    // Branch target immediate.
    tcti_out_label(s, label);
}

/* The same against a constant, which the gadget reads before the target. */
static void tgen_brcondi(TCGContext *s, TCGType type, TCGCond cond,
                         TCGReg a1, tcg_target_long a2, TCGLabel *label)
{
    static uint8_t last_brcond;
    unsigned copy;
    const void *(*gadget)[TCG_TARGET_GP_REGS];

    if (type == TCG_TYPE_I32) {
        TCTI_SELECT_CONDITION(gadget, gadget_brcondi_i32, cond);
    } else {
        TCTI_SELECT_CONDITION(gadget, gadget_brcondi_i64, cond);
    }

    copy = qatomic_read(&last_brcond) % TCG_TARGET_GP_REGS;
    qatomic_set(&last_brcond, copy + 1);
    tcg_out_binary_gadget(s, gadget, copy, a1);
    tcg_out64(s, a2);
    tcti_out_label(s, label);
}

static const TCGOutOpBrcond outop_brcond = {
    .base.static_constraint = C_O0_I2(r, ri),
    .out_rr = tgen_brcond,
    .out_ri = tgen_brcondi,
};

static void tgen_setcond(TCGContext *s, TCGType type, TCGCond cond,
                         TCGReg ret, TCGReg a1, TCGReg a2)
{
    const void *(*gadget)[TCTI_ALLOCATABLE_REGS][TCTI_ALLOCATABLE_REGS];

    if (type == TCG_TYPE_I32) {
        TCTI_SELECT_CONDITION(gadget, gadget_setcond_i32, cond);
    } else {
        TCTI_SELECT_CONDITION(gadget, gadget_setcond_i64, cond);
    }
    tcg_out_ternary_gadget(s, gadget, ret, a1, a2);
}

static const TCGOutOpSetcond outop_setcond = {
    .base.static_constraint = C_O1_I2(r, r, r),
    .out_rrr = tgen_setcond,
};

/* Set the host flags for the gadget that comes next. */
static void tgen_cmp(TCGContext *s, TCGType type, TCGReg a1, TCGReg a2)
{
    if (type == TCG_TYPE_I32) {
        tcg_out_binary_gadget(s, gadget_cmp_i32, a1, a2);
    } else {
        tcg_out_binary_gadget(s, gadget_cmp_i64, a1, a2);
    }
}

static void tgen_negsetcond(TCGContext *s, TCGType type, TCGCond cond,
                            TCGReg ret, TCGReg a1, TCGReg a2)
{
    const void **gadget;

    TCTI_SELECT_CONDITION(gadget, gadget_csetm, cond);
    tgen_cmp(s, type, a1, a2);
    tcg_out_unary_gadget(s, gadget, ret);
}

static const TCGOutOpSetcond outop_negsetcond = {
    .base.static_constraint = C_O1_I2(r, r, r),
    .out_rrr = tgen_negsetcond,
};

static void tgen_movcond(TCGContext *s, TCGType type, TCGCond cond,
                         TCGReg ret, TCGReg c1, TCGArg c2, bool const_c2,
                         TCGArg vt, bool const_vt, TCGArg vf, bool const_vf)
{
    const void *(*gadget)[TCTI_ALLOCATABLE_REGS][TCTI_ALLOCATABLE_REGS];
    TCGArg tmp;

    tcg_debug_assert(!const_c2 && !const_vt && !const_vf);

    // We only have gadgets for one of each condition and its inverse.
    switch (cond) {
    case TCG_COND_NE:
    case TCG_COND_GE:
    case TCG_COND_GT:
    case TCG_COND_GEU:
    case TCG_COND_GTU:
        cond = tcg_invert_cond(cond);
        tmp = vt;
        vt = vf;
        vf = tmp;
        break;
    default:
        break;
    }

    switch (cond) {
    case TCG_COND_EQ:  gadget = gadget_csel_eq; break;
    case TCG_COND_LT:  gadget = gadget_csel_lt; break;
    case TCG_COND_LE:  gadget = gadget_csel_le; break;
    case TCG_COND_LTU: gadget = gadget_csel_lo; break;
    case TCG_COND_LEU: gadget = gadget_csel_ls; break;
    default:
        g_assert_not_reached();
    }

    tgen_cmp(s, type, c1, c2);
    tcg_out_ternary_gadget(s, gadget, ret, vt, vf);
}

static const TCGOutOpMovcond outop_movcond = {
    .base.static_constraint = C_O1_I4(r, r, r, r, r),
    .out = tgen_movcond,
};

/**
 * Host memory accesses.
 */

#define TCTI_OUTOP_LOAD(op, gadget) \
    static void tgen_ ## op(TCGContext *s, TCGType type, TCGReg dest, \
                            TCGReg base, intptr_t offset) \
    { \
        tcg_out_ldst_gadget(s, gadget, dest, base, offset); \
    } \
    static const TCGOutOpLoad outop_ ## op = { \
        .base.static_constraint = C_O1_I1(r, r), \
        .out = tgen_ ## op, \
    }

/* Nobody looks at the bits above a 32-bit value, so extending to 64 bits is fine. */
TCTI_OUTOP_LOAD(ld8u,  gadget_ld8u);
TCTI_OUTOP_LOAD(ld8s,  gadget_ld8s_i64);
TCTI_OUTOP_LOAD(ld16u, gadget_ld16u);
TCTI_OUTOP_LOAD(ld16s, gadget_ld16s_i64);
TCTI_OUTOP_LOAD(ld32u, gadget_ld32u);
TCTI_OUTOP_LOAD(ld32s, gadget_ld32s_i64);

static void tgen_st8(TCGContext *s, TCGType type, TCGReg data,
                     TCGReg base, intptr_t offset)
{
    tcg_out_ldst_gadget(s, gadget_st8, data, base, offset);
}

static const TCGOutOpStore outop_st8 = {
    .base.static_constraint = C_O0_I2(r, r),
    .out_r = tgen_st8,
};

static void tgen_st16(TCGContext *s, TCGType type, TCGReg data,
                      TCGReg base, intptr_t offset)
{
    tcg_out_ldst_gadget(s, gadget_st16, data, base, offset);
}

static const TCGOutOpStore outop_st16 = {
    .base.static_constraint = C_O0_I2(r, r),
    .out_r = tgen_st16,
};

static const TCGOutOpStore outop_st = {
    .base.static_constraint = C_O0_I2(r, r),
    .out_r = tcg_out_st,
};

/**
 * Guest memory accesses.
 */

/* We load both fields of CPUTLBDescFast with one instruction. */
#define MIN_TLB_MASK_TABLE_OFS  -512

typedef const void * const TCTILdstGadgets[TCTI_ALLOCATABLE_REGS][TCTI_ALLOCATABLE_REGS];

/*
 * The gadgets for one kind of guest access. There are two sets for each: plain
 * ones, and ordered ones for tcg_ldst_ordered(), which take the place of a
 * barrier gadget before every access.
 */
typedef struct TCTILdst {
    TCTILdstGadgets *slowpath;
    TCTILdstGadgets *aligned;
    TCTILdstGadgets *unaligned;
} TCTILdst;

#define TCTI_LDST_KIND(name, unaligned, suffix) \
    { &gadget_ ## name ## _slowpath_ ## suffix, \
      gadget_ ## name ## _aligned_ ## suffix, \
      gadget_ ## name ## _ ## unaligned ## _ ## suffix }

/* Indexed [is_ordered][is_a64]. */
#define TCTI_LDST_KINDS(name, unaligned) { \
    { TCTI_LDST_KIND(name, unaligned, a32), \
      TCTI_LDST_KIND(name, unaligned, a64) }, \
    { TCTI_LDST_KIND(name, unaligned, ord_a32), \
      TCTI_LDST_KIND(name, unaligned, ord_a64) }, \
}

#define TCTI_LDST(name)       TCTI_LDST_KINDS(name, unaligned)
/* Bytes are always aligned. */
#define TCTI_LDST_BYTE(name)  TCTI_LDST_KINDS(name, aligned)

/*
 * Whether a TLB fast-path gadget can serve this access. The gadgets are built
 * for one guest page size, which TCG's common code knows only at run time.
 */
static bool tcti_has_fast_path(TCGContext *s, unsigned mmu_idx, bool ordered)
{
    if (mmu_idx >= (ordered ? TCTI_TLB_ORDERED_MMU_INDICES
                            : TCTI_TLB_FAST_MMU_INDICES) ||
        TARGET_PAGE_BITS != TCTI_TLB_PAGE_BITS) {
        return false;
    }
    tcg_debug_assert(tlb_mask_table_ofs(s, mmu_idx) == TCTI_TLB_FAST_OFS(mmu_idx));
    return true;
}

static void tcti_out_qemu_ldst(TCGContext *s, const TCTILdst ldst[2][2],
                               TCGReg data, TCGReg addr, MemOpIdx oi)
{
    bool ordered = tcg_ldst_ordered(s);
    const TCTILdst *l = &ldst[ordered][s->addr_type != TCG_TYPE_I32];
    MemOp opc = get_memop(oi);
    MemOp s_bits = opc & MO_SIZE;
    unsigned idx = get_mmuidx(oi);
    TCGAtomAlign aa;
    TCTILdstGadgets *gadgets = l->slowpath;

    // TCG swaps for us, as we said that we can't.
    tcg_debug_assert(!(opc & MO_BSWAP));
    tcg_debug_assert(data < TCTI_ALLOCATABLE_REGS && addr < TCTI_ALLOCATABLE_REGS);

    aa = atom_and_align_for_opc(s, opc,
                                have_lse2 ? MO_ATOM_WITHIN16
                                          : MO_ATOM_IFALIGN,
                                false);

    // The fast paths can check for no alignment and for natural alignment. An
    // alignment in between counts as natural; the helper takes care of the rest.
    if (tcti_has_fast_path(s, idx, ordered) && aa.align <= s_bits) {
        gadgets = aa.align ? &l->aligned[idx] : &l->unaligned[idx];
    }

    tcg_out_gadget(s, (*gadgets)[data][addr]);
    tcg_out64(s, oi);
}

static void tgen_qemu_ld(TCGContext *s, TCGType type, TCGReg data,
                         TCGReg addr, MemOpIdx oi)
{
    static const TCTILdst loads[MO_SSIZE + 1][2][2] = {
        [MO_UB] = TCTI_LDST_BYTE(qemu_ld_ub),
        [MO_SB] = TCTI_LDST_BYTE(qemu_ld_sb),
        [MO_UW] = TCTI_LDST(qemu_ld_uw),
        [MO_SW] = TCTI_LDST(qemu_ld_sw),
        [MO_UL] = TCTI_LDST(qemu_ld_ul),
        [MO_SL] = TCTI_LDST(qemu_ld_sl),
        [MO_UQ] = TCTI_LDST(qemu_ld_uq),
    };
    MemOp opc = get_memop(oi) & MO_SSIZE;

    tcg_debug_assert(loads[opc][0][0].slowpath);
    tcti_out_qemu_ldst(s, loads[opc], data, addr, oi);
}

static const TCGOutOpQemuLdSt outop_qemu_ld = {
    .base.static_constraint = C_O1_I1(r, r),
    .out = tgen_qemu_ld,
};

static void tgen_qemu_st(TCGContext *s, TCGType type, TCGReg data,
                         TCGReg addr, MemOpIdx oi)
{
    static const TCTILdst stores[MO_64 + 1][2][2] = {
        [MO_8]  = TCTI_LDST_BYTE(qemu_st_ub),
        [MO_16] = TCTI_LDST(qemu_st_uw),
        [MO_32] = TCTI_LDST(qemu_st_ul),
        [MO_64] = TCTI_LDST(qemu_st_uq),
    };
    MemOp opc = get_memop(oi) & MO_SIZE;

    tcg_debug_assert(opc <= MO_64);
    tcti_out_qemu_ldst(s, stores[opc], data, addr, oi);
}

static const TCGOutOpQemuLdSt outop_qemu_st = {
    .base.static_constraint = C_O0_I2(r, r),
    .out = tgen_qemu_st,
};

/*
 * The 128-bit gadgets: one per address register, for each fast-path MMU
 * index and alignment check (none, 16 or 32 bytes), and a slow path.
 */
typedef const void *TCTIGadgetI128[TCG_TARGET_GP_REGS];

typedef struct TCTILdstI128 {
    TCTIGadgetI128 *slowpath;
    /* Indexed [alignment check]. */
    TCTIGadgetI128 *const *fast[3];
} TCTILdstI128;

#define TCTI_LDST_I128_KIND(name) \
    { &gadget_ ## name ## _slowpath, \
      { gadget_ ## name ## _a0, gadget_ ## name ## _a16, \
        gadget_ ## name ## _a32 } }

/* Indexed [is_ordered][is_a64], as TCTI_LDST_KINDS(). */
#define TCTI_LDST_I128(name) { \
    { TCTI_LDST_I128_KIND(name ## _a32), \
      TCTI_LDST_I128_KIND(name ## _a64) }, \
    { TCTI_LDST_I128_KIND(name ## _ord_a32), \
      TCTI_LDST_I128_KIND(name ## _ord_a64) }, \
}

static void tcti_out_qemu_ldst_i128(TCGContext *s, bool is_ld, TCGReg addr,
                                    MemOpIdx oi)
{
    static const TCTILdstI128 ldst[2][2][2] = {
        TCTI_LDST_I128(qemu_st_i128), TCTI_LDST_I128(qemu_ld_i128),
    };
    MemOp opc = get_memop(oi);
    unsigned mmu_idx = get_mmuidx(oi);
    unsigned a_bits = memop_alignment_bits(opc);
    bool ordered = tcg_ldst_ordered(s);
    const TCTILdstI128 *l = &ldst[is_ld][ordered][s->addr_type != TCG_TYPE_I32];
    TCTIGadgetI128 *gadget = l->slowpath;

    tcg_debug_assert(!(opc & MO_BSWAP));

    /* An alignment the gadget does not check is left to the slow path. */
    if (tcti_has_fast_path(s, mmu_idx, ordered) && a_bits <= 5) {
        gadget = l->fast[a_bits == 0 ? 0 : a_bits <= 4 ? 1 : 2][mmu_idx];
    }
    tcg_out_gadget(s, (*gadget)[addr]);
    tcg_out64(s, oi);
}

static void tgen_qemu_ld2(TCGContext *s, TCGType type, TCGReg datalo,
                          TCGReg datahi, TCGReg addr, MemOpIdx oi)
{
    tcg_debug_assert(type == TCG_TYPE_I128);
    tcg_debug_assert(datalo == TCG_REG_R0 && datahi == TCG_REG_R1);
    tcti_out_qemu_ldst_i128(s, true, addr, oi);
}

static const TCGOutOpQemuLdSt2 outop_qemu_ld2 = {
    .base.static_constraint = C_O2_I1(a, b, r),
    .out = tgen_qemu_ld2,
};

static void tgen_qemu_st2(TCGContext *s, TCGType type, TCGReg datalo,
                          TCGReg datahi, TCGReg addr, MemOpIdx oi)
{
    tcg_debug_assert(type == TCG_TYPE_I128);
    tcg_debug_assert(datalo == TCG_REG_R2 && datahi == TCG_REG_R3);
    tcti_out_qemu_ldst_i128(s, false, addr, oi);
}

static const TCGOutOpQemuLdSt2 outop_qemu_st2 = {
    .base.static_constraint = C_O0_I3(c, d, r),
    .out = tgen_qemu_st2,
};

/**
 * Operations that we leave to TCG, which expands them or calls a helper.
 */

#define TCTI_NOT_IMPLEMENTED(kind, op) \
    static const kind outop_ ## op = { \
        .base.static_constraint = C_NotImplemented, \
    }

TCTI_NOT_IMPLEMENTED(TCGOutOpUnary,     ctpop);
TCTI_NOT_IMPLEMENTED(TCGOutOpUnary,     revbit8);
TCTI_NOT_IMPLEMENTED(TCGOutOpBinary,    smax);
TCTI_NOT_IMPLEMENTED(TCGOutOpBinary,    smin);
TCTI_NOT_IMPLEMENTED(TCGOutOpBinary,    umax);
TCTI_NOT_IMPLEMENTED(TCGOutOpBinary,    umin);
TCTI_NOT_IMPLEMENTED(TCGOutOpDivRem,    divs2);
TCTI_NOT_IMPLEMENTED(TCGOutOpDivRem,    divu2);
TCTI_NOT_IMPLEMENTED(TCGOutOpExtract2,  extract2);
TCTI_NOT_IMPLEMENTED(TCGOutOpLea,       lea);
TCTI_NOT_IMPLEMENTED(TCGOutOpMul2,      muls2);
TCTI_NOT_IMPLEMENTED(TCGOutOpMul2,      mulu2);

/* Test if a constant matches the constraint. */
static bool tcg_target_const_match(int64_t val, int ct,
                                   TCGType type, TCGCond cond, int vece)
{
    return ct & TCG_CT_CONST;
}

static void tcg_out_nop_fill(tcg_insn_unit *p, int count)
{
    memset(p, 0, sizeof(*p) * count);
}

/***************************
 *  TCG Vector Operations  *
 ***************************/

//
// Helper for emitting DUPI (immediate DUP) instructions.
//
#define tcg_out_dupi_gadget(s, name, q, rd, op, cmode, arg) \
    if (q) { \
        tcg_out_gadget(s, gadget_ ## name ## _cmode_ ## cmode ## _op ## op ## _q1[rd][arg]); \
    } else { \
        tcg_out_gadget(s, gadget_ ## name ## _cmode_ ## cmode ## _op ## op ## _q0[rd][arg]); \
    }


//
// Helpers for emitting D/Q variant instructions.
//
#define tcg_out_dq_gadget(s, name, arity, is_q, args...) \
    if (is_q) { \
        tcg_out_ ## arity ## _gadget(s, gadget_ ## name ## _q, args); \
    } else { \
        tcg_out_ ## arity ## _gadget(s, gadget_ ## name ## _d, args); \
    }

#define tcg_out_unary_dq_gadget(s, name, is_q, a) \
    tcg_out_dq_gadget(s, name, unary, is_q, a) 
#define tcg_out_binary_dq_gadget(s, name, is_q, a, b) \
    tcg_out_dq_gadget(s, name, binary, is_q, a, b)
#define tcg_out_ternary_dq_gadget(s, name, is_q, a, b, c) \
    tcg_out_dq_gadget(s, name, ternary, is_q, a, b, c)


//
// Helper for emitting the gadget appropriate for a vector's size.
//
#define tcg_out_sized_vector_gadget(s, name, arity, vece, args...) \
    switch(vece) { \
        case MO_8: \
            if (type == TCG_TYPE_V64) { \
                tcg_out_ ## arity ## _gadget(s, gadget_ ## name ## _8b, args); \
            } else { \
                tcg_out_ ## arity ## _gadget(s, gadget_ ## name ## _16b, args); \
            } \
            break; \
        case MO_16: \
            if (type == TCG_TYPE_V64) { \
                tcg_out_ ## arity ## _gadget(s, gadget_ ## name ## _4h, args); \
            } else { \
                tcg_out_ ## arity ## _gadget(s, gadget_ ## name ## _8h, args); \
            } \
            break; \
        case MO_32: \
            if (type == TCG_TYPE_V64) { \
                tcg_out_ ## arity ## _gadget(s, gadget_ ## name ## _2s, args); \
            } else { \
                tcg_out_ ## arity ## _gadget(s, gadget_ ## name ## _4s, args); \
            } \
            break; \
        case MO_64: \
            if (type == TCG_TYPE_V128) { \
                tcg_out_ ## arity ## _gadget(s, gadget_ ## name ## _2d, args); \
            } \
            else { \
                g_assert_not_reached(); \
            } \
            break;  \
        default: \
            g_assert_not_reached(); \
    } 
#define tcg_out_sized_vector_gadget_no64(s, name, arity, vece, args...) \
    switch(vece) { \
        case MO_8: \
            if (type == TCG_TYPE_V64) { \
                tcg_out_ ## arity ## _gadget(s, gadget_ ## name ## _8b, args); \
            } else { \
                tcg_out_ ## arity ## _gadget(s, gadget_ ## name ## _16b, args); \
            } \
            break; \
        case MO_16: \
            if (type == TCG_TYPE_V64) { \
                tcg_out_ ## arity ## _gadget(s, gadget_ ## name ## _4h, args); \
            } else { \
                tcg_out_ ## arity ## _gadget(s, gadget_ ## name ## _8h, args); \
            } \
            break; \
        case MO_32: \
            if (type == TCG_TYPE_V64) { \
                tcg_out_ ## arity ## _gadget(s, gadget_ ## name ## _2s, args); \
            } else { \
                tcg_out_ ## arity ## _gadget(s, gadget_ ## name ## _4s, args); \
            } \
            break; \
        default: \
            g_assert_not_reached(); \
    } 


#define tcg_out_unary_vector_gadget(s, name, vece, a) \
    tcg_out_sized_vector_gadget(s, name, unary, vece, a)
#define tcg_out_binary_vector_gadget(s, name, vece, a, b) \
    tcg_out_sized_vector_gadget(s, name, binary, vece, a, b)
#define tcg_out_ternary_vector_gadget(s, name, vece, a, b, c) \
    tcg_out_sized_vector_gadget(s, name, ternary, vece, a, b, c)

#define tcg_out_ternary_vector_gadget_no64(s, name, vece, a, b, c) \
    tcg_out_sized_vector_gadget_no64(s, name, ternary, vece, a, b, c)


#define tcg_out_sized_gadget_with_scalar(s, name, arity, is_scalar, vece, args...) \
    if (is_scalar) { \
        tcg_out_ ## arity ## _gadget(s, gadget_ ## name ## _scalar, args); \
    } else { \
        tcg_out_sized_vector_gadget(s, name, arity, vece, args); \
    }

#define tcg_out_ternary_vector_gadget_with_scalar(s, name, is_scalar, vece, a, b, c) \
    tcg_out_sized_gadget_with_scalar(s, name, ternary, is_scalar, vece, a, b, c)

#define tcg_out_ternary_immediate_vector_gadget_with_scalar(s, name, is_scalar, vece, a, b, c) \
    tcg_out_sized_gadget_with_scalar(s, name, ternary_immediate, is_scalar, vece, a, b, c)

/* Return true if v16 is a valid 16-bit shifted immediate.  */
static bool is_shimm16(uint16_t v16, int *cmode, int *imm8)
{
    if (v16 == (v16 & 0xff)) {
        *cmode = 0x8;
        *imm8 = v16 & 0xff;
        return true;
    } else if (v16 == (v16 & 0xff00)) {
        *cmode = 0xa;
        *imm8 = v16 >> 8;
        return true;
    }
    return false;
}


/** Core vector operation emission. */
static void tcg_out_vec_op(TCGContext *s, TCGOpcode opc, unsigned vecl, unsigned vece,
    const TCGArg args[TCG_MAX_OP_ARGS], const int const_args[TCG_MAX_OP_ARGS])
{
    TCGType type = vecl + TCG_TYPE_V64;
    TCGArg r0, r1, r2, r3, w0, w1, w2, w3;

    // Typing flags for vector operations.
    bool is_v128 = (type == TCG_TYPE_V128);
    bool is_scalar = !is_v128 && (vece == MO_64);

    // Argument shortcuts.
    r0 = args[0];
    r1 = args[1];
    r2 = args[2];
    r3 = args[3];

    // Offset argument shortcuts; offset to convert register numbers to gadget numberes.
    w0 = args[0] - TCG_REG_V16;
    w1 = args[1] - TCG_REG_V16;
    w2 = args[2] - TCG_REG_V16;
    w3 = args[3] - TCG_REG_V16;

    switch (opc) {

    case INDEX_op_ld_vec:
        tcg_out_ld(s, type, r0, r1, r2);
        break;

    case INDEX_op_st_vec:
        // A zero just put in the register for this store stores without it.
        if (is_v128 && r1 == TCG_AREG0 && tcti_last_zero_q.reg == r0 &&
            tcti_last_zero_q.end == s->code_ptr &&
            !tcti_label_within(s, tcti_last_zero_q.start, s->code_ptr) &&
            tcti_drop_zero_q(s, r0)) {
            tcti_rewind(s, tcti_last_zero_q.start);
            tcg_out_gadget(s, gadget_st_zero_q_env);
            tcg_out64(s, r2);
            break;
        }
        tcg_out_st(s, type, r0, r1, r2);
        break;

    // Duplciate memory to all vector elements.
    case INDEX_op_dupm_vec:
        // DUPM handles normalization itself; pass arguments raw.
        tcg_out_dupm_vec(s, type, vece, r0, r1, r2);
        break;

    case INDEX_op_add_vec:
        tcg_out_ternary_vector_gadget_with_scalar(s, add, is_scalar, vece, w0, w1, w2);
        break;

    case INDEX_op_sub_vec:
        tcg_out_ternary_vector_gadget_with_scalar(s, sub, is_scalar, vece, w0, w1, w2);
        break;

    case INDEX_op_mul_vec: // optional
        tcg_out_ternary_vector_gadget_no64(s, mul, vece, w0, w1, w2);
        break;

    case INDEX_op_neg_vec: // optional
        tcg_out_sized_gadget_with_scalar(s, neg, binary, is_scalar, vece, w0, w1);
        break;

    case INDEX_op_abs_vec: // optional
        tcg_out_sized_gadget_with_scalar(s, abs, binary, is_scalar, vece, w0, w1);
        break;

    case INDEX_op_and_vec: // optional
        tcg_out_ternary_dq_gadget(s, and, is_v128, w0, w1, w2);
        break;

    case INDEX_op_or_vec:
        tcg_out_ternary_dq_gadget(s, or, is_v128, w0, w1, w2);
        break;

    case INDEX_op_andc_vec:
        tcg_out_ternary_dq_gadget(s, andc, is_v128, w0, w1, w2);
        break;

    case INDEX_op_orc_vec: // optional
        tcg_out_ternary_dq_gadget(s, orc, is_v128, w0, w1, w2);
        break;

    case INDEX_op_xor_vec:
        tcg_out_ternary_dq_gadget(s, xor, is_v128, w0, w1, w2);
        break;

    case INDEX_op_ssadd_vec:
        tcg_out_ternary_vector_gadget_with_scalar(s, ssadd, is_scalar, vece, w0, w1, w2);
        break;

    case INDEX_op_sssub_vec:
        tcg_out_ternary_vector_gadget_with_scalar(s, sssub, is_scalar, vece, w0, w1, w2);
        break;

    case INDEX_op_usadd_vec:
        tcg_out_ternary_vector_gadget_with_scalar(s, usadd, is_scalar, vece, w0, w1, w2);
        break;

    case INDEX_op_ussub_vec:
        tcg_out_ternary_vector_gadget_with_scalar(s, ussub, is_scalar, vece, w0, w1, w2);
        break;

    case INDEX_op_smax_vec:
        tcg_out_ternary_vector_gadget_no64(s, smax, vece, w0, w1, w2);
        break;

    case INDEX_op_smin_vec:
        tcg_out_ternary_vector_gadget_no64(s, smin, vece, w0, w1, w2);
        break;

    case INDEX_op_umax_vec:
        tcg_out_ternary_vector_gadget_no64(s, umax, vece, w0, w1, w2);
        break;

    case INDEX_op_umin_vec:
        tcg_out_ternary_vector_gadget_no64(s, umin, vece, w0, w1, w2);
        break;

    case INDEX_op_not_vec: // optional
        tcg_out_binary_dq_gadget(s, not, is_v128, w0, w1);
        break;

    case INDEX_op_shlv_vec:
        tcg_out_ternary_vector_gadget_with_scalar(s, shlv, is_scalar, vece, w0, w1, w2);
        break;

    case INDEX_op_aa64_sshl_vec:
        tcg_out_ternary_vector_gadget_with_scalar(s, sshl, is_scalar, vece, w0, w1, w2);
        break;

    case INDEX_op_cmp_vec:
        switch (args[3]) {
            case TCG_COND_EQ:
                tcg_out_ternary_vector_gadget_with_scalar(s, cmeq, is_scalar, vece, w0, w1, w2);
                break;
            case TCG_COND_NE:
                tcg_out_ternary_vector_gadget_with_scalar(s, cmeq, is_scalar, vece, w0, w1, w2);
                tcg_out_binary_dq_gadget(s, not, is_v128, w0, w0);
                break;
            case TCG_COND_GT:
                tcg_out_ternary_vector_gadget_with_scalar(s, cmgt, is_scalar, vece, w0, w1, w2);
                break;
            case TCG_COND_LE:
                tcg_out_ternary_vector_gadget_with_scalar(s, cmge, is_scalar, vece, w0, w2, w1);
                break;
            case TCG_COND_GE:
                tcg_out_ternary_vector_gadget_with_scalar(s, cmge, is_scalar, vece, w0, w1, w2);
                break;
            case TCG_COND_LT:
                tcg_out_ternary_vector_gadget_with_scalar(s, cmgt, is_scalar, vece, w0, w2, w1);
                break;
            case TCG_COND_GTU:
                tcg_out_ternary_vector_gadget_with_scalar(s, cmhi, is_scalar, vece, w0, w1, w2);
                break;
            case TCG_COND_LEU:
                tcg_out_ternary_vector_gadget_with_scalar(s, cmhs, is_scalar, vece, w0, w2, w1);
                break;
            case TCG_COND_GEU:
                tcg_out_ternary_vector_gadget_with_scalar(s, cmhs, is_scalar, vece, w0, w1, w2);
                break;
            case TCG_COND_LTU:
                tcg_out_ternary_vector_gadget_with_scalar(s, cmhi, is_scalar, vece, w0, w2, w1);
                break;
            default:
                g_assert_not_reached();
        }
        break;

    case INDEX_op_bitsel_vec: // optional
    {
        if (r0 == r3) {
            tcg_out_ternary_dq_gadget(s, bit, is_v128, w0, w2, w1);
        } else if (r0 == r2) {
            tcg_out_ternary_dq_gadget(s, bif, is_v128, w0, w3, w1);
        } else {
            if (r0 != r1) {
                tcg_out_mov(s, type, r0, r1);
            }
            tcg_out_ternary_dq_gadget(s, bsl, is_v128, w0, w2, w3);
        }
        break;
    }

    /* inhibit compiler warning because we use imm as a register */
    case INDEX_op_shli_vec:
        tcg_out_ternary_immediate_vector_gadget_with_scalar(s, shl, is_scalar, vece, w0, w1, r2);
        break;
    case INDEX_op_shri_vec:
        tcg_out_ternary_immediate_vector_gadget_with_scalar(s, ushr, is_scalar, vece, w0, w1, r2 - 1);
        break;
    case INDEX_op_sari_vec:
        tcg_out_ternary_immediate_vector_gadget_with_scalar(s, sshr, is_scalar, vece, w0, w1, r2 - 1);
        break;
    case INDEX_op_aa64_sli_vec:
        tcg_out_ternary_immediate_vector_gadget_with_scalar(s, sli, is_scalar, vece, w0, w2, r3);
        break;

    case INDEX_op_mov_vec:  /* Always emitted via tcg_out_mov.  */
    case INDEX_op_dup_vec:  /* Always emitted via tcg_out_dup_vec.  */
    default:
        g_assert_not_reached();
    }
}


int tcg_can_emit_vec_op(TCGOpcode opc, TCGType type, unsigned vece)
{
    switch (opc) {
    case INDEX_op_add_vec:
    case INDEX_op_sub_vec:
    case INDEX_op_and_vec:
    case INDEX_op_or_vec:
    case INDEX_op_xor_vec:
    case INDEX_op_andc_vec:
    case INDEX_op_orc_vec:
    case INDEX_op_neg_vec:
    case INDEX_op_abs_vec:
    case INDEX_op_not_vec:
    case INDEX_op_cmp_vec:
    case INDEX_op_shli_vec:
    case INDEX_op_shri_vec:
    case INDEX_op_sari_vec:
    case INDEX_op_ssadd_vec:
    case INDEX_op_sssub_vec:
    case INDEX_op_usadd_vec:
    case INDEX_op_ussub_vec:
    case INDEX_op_shlv_vec:
    case INDEX_op_bitsel_vec:
        return 1;
    case INDEX_op_rotli_vec:
    case INDEX_op_shrv_vec:
    case INDEX_op_sarv_vec:
    case INDEX_op_rotlv_vec:
    case INDEX_op_rotrv_vec:
        return -1;
    case INDEX_op_mul_vec:
    case INDEX_op_smax_vec:
    case INDEX_op_smin_vec:
    case INDEX_op_umax_vec:
    case INDEX_op_umin_vec:
        return vece < MO_64;

    default:
        return 0;
    }
}

void tcg_expand_vec_op(TCGOpcode opc, TCGType type, unsigned vece,
                       TCGArg a0, ...)
{
    va_list va;
    TCGv_vec v0, v1, v2, t1, t2, c1;
    TCGArg a2;


    va_start(va, a0);
    v0 = temp_tcgv_vec(arg_temp(a0));
    v1 = temp_tcgv_vec(arg_temp(va_arg(va, TCGArg)));
    a2 = va_arg(va, TCGArg);
    va_end(va);

    switch (opc) {
    case INDEX_op_rotli_vec:
        t1 = tcg_temp_new_vec(type);
        tcg_gen_shri_vec(vece, t1, v1, -a2 & ((8 << vece) - 1));
        vec_gen_4(INDEX_op_aa64_sli_vec, type, vece,
                  tcgv_vec_arg(v0), tcgv_vec_arg(t1), tcgv_vec_arg(v1), a2);
        tcg_temp_free_vec(t1);
        break;

    case INDEX_op_shrv_vec:
    case INDEX_op_sarv_vec:
        /* Right shifts are negative left shifts for AArch64.  */
        v2 = temp_tcgv_vec(arg_temp(a2));
        t1 = tcg_temp_new_vec(type);
        tcg_gen_neg_vec(vece, t1, v2);
        opc = (opc == INDEX_op_shrv_vec
               ? INDEX_op_shlv_vec : INDEX_op_aa64_sshl_vec);
        vec_gen_3(opc, type, vece, tcgv_vec_arg(v0),
                  tcgv_vec_arg(v1), tcgv_vec_arg(t1));
        tcg_temp_free_vec(t1);
        break;

    case INDEX_op_rotlv_vec:
        v2 = temp_tcgv_vec(arg_temp(a2));
        t1 = tcg_temp_new_vec(type);
        c1 = tcg_constant_vec(type, vece, 8 << vece);
        tcg_gen_sub_vec(vece, t1, v2, c1);
        /* Right shifts are negative left shifts for AArch64.  */
        vec_gen_3(INDEX_op_shlv_vec, type, vece, tcgv_vec_arg(t1),
                  tcgv_vec_arg(v1), tcgv_vec_arg(t1));
        vec_gen_3(INDEX_op_shlv_vec, type, vece, tcgv_vec_arg(v0),
                  tcgv_vec_arg(v1), tcgv_vec_arg(v2));
        tcg_gen_or_vec(vece, v0, v0, t1);
        tcg_temp_free_vec(t1);
        break;

    case INDEX_op_rotrv_vec:
        v2 = temp_tcgv_vec(arg_temp(a2));
        t1 = tcg_temp_new_vec(type);
        t2 = tcg_temp_new_vec(type);
        c1 = tcg_constant_vec(type, vece, 8 << vece);
        tcg_gen_neg_vec(vece, t1, v2);
        tcg_gen_sub_vec(vece, t2, c1, v2);
        /* Right shifts are negative left shifts for AArch64.  */
        vec_gen_3(INDEX_op_shlv_vec, type, vece, tcgv_vec_arg(t1),
                  tcgv_vec_arg(v1), tcgv_vec_arg(t1));
        vec_gen_3(INDEX_op_shlv_vec, type, vece, tcgv_vec_arg(t2),
                  tcgv_vec_arg(v1), tcgv_vec_arg(t2));
        tcg_gen_or_vec(vece, v0, t1, t2);
        tcg_temp_free_vec(t1);
        tcg_temp_free_vec(t2);
        break;

    default:
        g_assert_not_reached();
    }
}


/* Generate DUPI (move immediate) vector ops. */
static bool tcg_out_optimized_dupi_vec(TCGContext *s, TCGType type, unsigned vece, TCGReg rd, int64_t v64)
{
    bool q = (type == TCG_TYPE_V128);
    int cmode, imm8, i;

    // If we're copying an 8b immediate, we implicitly have a simple gadget for this,
    // since there are only 256 possible values * 16 registers. Emit a MOVI gadget implicitly.
    if (vece == MO_8) {
        imm8 = (uint8_t)v64;
        tcg_out_dupi_gadget(s, movi, q, rd, 0, e, imm8);
        return true;
    }

    // Otherwise, if we have a value that's all 0x00 and 0xFF bytes,
    // we can use the scalar variant of MOVI (op=1, cmode=e), which handles
    // that case directly.
    for (i = imm8 = 0; i < 8; i++) {
        uint8_t byte = v64 >> (i * 8);
        if (byte == 0xff) {
            imm8 |= 1 << i;
        } else if (byte != 0) {
            goto fail_bytes;
        }
    }
    tcg_out_dupi_gadget(s, movi, q, rd, 1, e, imm8);
    return true;
 fail_bytes:

    // Handle 16B moves.
    if (vece == MO_16) {
        uint16_t v16 = v64;

        // Check to see if we have a value representable in as a MOV imm8, possibly via a shift.
        if (is_shimm16(v16, &cmode, &imm8)) {
            // Output the corret instruction CMode for either a regular MOVI (8) or a LSL8 MOVI (a).
            if (cmode == 0x8) {
                tcg_out_dupi_gadget(s, movi, q, rd, 0, 8, imm8);
            } else {
                tcg_out_dupi_gadget(s, movi, q, rd, 0, a, imm8);
            }
            return true;
        }

        // Check to see if we have a value representable in as an inverted MOV imm8, possibly via a shift.
        if (is_shimm16(~v16, &cmode, &imm8)) {
            // Output the corret instruction CMode for either a regular MOVI (8) or a LSL8 MOVI (a).
            if (cmode == 0x8) {
                tcg_out_dupi_gadget(s, mvni, q, rd, 0, 8, imm8);
            } else {
                tcg_out_dupi_gadget(s, mvni, q, rd, 0, a, imm8);
            }
            return true;
        }

        // If we can't perform either of the optimizations, we'll need to do this in two steps.
        // Normally, we'd emit a gadget for both steps, but in this case that'd result in needing -way-
        // too many gadgets. We'll emit two, instead.
        tcg_out_dupi_gadget(s, movi, q, rd, 0, 8, v16 & 0xff);
        tcg_out_dupi_gadget(s, orr,  q, rd, 0, a, v16 >> 8);
        return true;
    }

    // FIXME: implement 32B move optimizations

     
    // Try to create optimized 32B moves.
    //else if (vece == MO_32) {
    //    uint32_t v32 = v64;
    //    uint32_t n32 = ~v32;

    //    if (is_shimm32(v32, &cmode, &imm8) ||
    //        is_soimm32(v32, &cmode, &imm8) ||
    //        is_fimm32(v32, &cmode, &imm8)) {
    //        tcg_out_insn(s, 3606, MOVI, q, rd, 0, cmode, imm8);
    //        return;
    //    }
    //    if (is_shimm32(n32, &cmode, &imm8) ||
    //        is_soimm32(n32, &cmode, &imm8)) {
    //        tcg_out_insn(s, 3606, MVNI, q, rd, 0, cmode, imm8);
    //        return;
    //    }

    //    //
    //    // Restrict the set of constants to those we can load with
    //    // two instructions.  Others we load from the pool.
    //    //
    //    i = is_shimm32_pair(v32, &cmode, &imm8);
    //    if (i) {
    //        tcg_out_insn(s, 3606, MOVI, q, rd, 0, cmode, imm8);
    //        tcg_out_insn(s, 3606, ORR, q, rd, 0, i, extract32(v32, i * 4, 8));
    //        return;
    //    }
    //    i = is_shimm32_pair(n32, &cmode, &imm8);
    //    if (i) {
    //        tcg_out_insn(s, 3606, MVNI, q, rd, 0, cmode, imm8);
    //        tcg_out_insn(s, 3606, BIC, q, rd, 0, i, extract32(n32, i * 4, 8));
    //        return;
    //    }
    //} 

    return false;
}


/* Emits instructions that can load an immediate into a vector. */
static void tcg_out_dupi_vec(TCGContext *s, TCGType type, unsigned vece, TCGReg rd, int64_t v64)
{
    tcg_insn_unit *start = s->code_ptr;
    TCGReg reg = rd;

    // Convert Rd into a simple gadget number.
    rd = rd - (TCG_REG_V16);

    // First, try to create an optimized implementation, if possible.
    if (tcg_out_optimized_dupi_vec(s, type, vece, rd, v64)) {
        if (type == TCG_TYPE_V128 && v64 == 0) {
            tcti_last_zero_q.start = start;
            tcti_last_zero_q.end = s->code_ptr;
            tcti_last_zero_q.reg = reg;
        }
        return;
    }

    // If we didn't, we'll need to load the full vector from memory.
    // Emit it into our bytecode stream as an immediate; which we'll then
    // load inside the gadget.
    if (type == TCG_TYPE_V128) {
        tcg_out_unary_gadget(s, gadget_ldi_q, rd);
        tcg_out64(s, v64);
        tcg_out64(s, v64);
    } else {
        tcg_out_unary_gadget(s, gadget_ldi_d, rd);
        tcg_out64(s, v64);
    }
}


/* Emits instructions that can load a register into a vector. */
static bool tcg_out_dup_vec(TCGContext *s, TCGType type, unsigned vece, TCGReg rd, TCGReg rs)
{
    // Compute the gadget index for the relevant vector register.
    TCGReg wd = rd - TCG_REG_V16;

    // There is nothing to duplicate if the element is as large as the vector.
    if (type == TCG_TYPE_V64 && vece == MO_64) {
        return tcg_out_mov(s, TCG_TYPE_I64, rd, rs);
    }

    // The source may be a general purpose register, or the lowest element of a vector.
    if (rs < TCG_REG_V0) {
        tcg_out_binary_vector_gadget(s, dup, vece, wd, rs);
    } else {
        tcg_out_binary_vector_gadget(s, dupe, vece, wd, rs - TCG_REG_V16);
    }
    return true;
}

static bool tcg_out_dupm_vec(TCGContext *s, TCGType type, unsigned vece, TCGReg r, TCGReg base, intptr_t offset)
{
    if (type == TCG_TYPE_V64 && vece == MO_64) {
        tcg_out_ld(s, TCG_TYPE_V64, r, base, offset);
        return true;
    }

    // Emit a DUPM gadget...
    tcg_out_binary_vector_gadget(s, dupm, vece, r - TCG_REG_V16, base);

    // ... and emit its int64 immediate offset.
    tcg_out64(s, offset);

    return true;
}


/********************************
 *  TCG Runtime & Platform Def  *
 *******************************/

static void tcg_target_init(TCGContext *s)
{
    // Registers available for each type of operation.
    tcg_target_available_regs[TCG_TYPE_I32]  = TCG_MASK_GP_REGISTERS;
    tcg_target_available_regs[TCG_TYPE_I64]  = TCG_MASK_GP_REGISTERS;
    tcg_target_available_regs[TCG_TYPE_V64]  = TCG_MASK_VECTOR_REGISTERS;
    tcg_target_available_regs[TCG_TYPE_V128] = TCG_MASK_VECTOR_REGISTERS;

    TCGReg unclobbered_registers[] = {
        // The register allocator doesn't use R16+, so we'll not bother protecting them.
        TCG_REG_R16, TCG_REG_R17, TCG_REG_R18, TCG_REG_R19,
        TCG_REG_R20, TCG_REG_R21, TCG_REG_R22, TCG_REG_R23,
        TCG_REG_R24, TCG_REG_R25, TCG_REG_R26, TCG_REG_R27,
        TCG_REG_R28, TCG_REG_R29, TCG_REG_R30, TCG_REG_R31,

        // R8-R12 are host x19-x23, which C preserves (tcti-gadget-gen.py).
        TCG_REG_R8,  TCG_REG_R9,  TCG_REG_R10, TCG_REG_R11, TCG_REG_R12,

        // Per our calling convention.
        TCG_REG_V8,  TCG_REG_V9,  TCG_REG_V10, TCG_REG_V11,
        TCG_REG_V12, TCG_REG_V13, TCG_REG_V14, TCG_REG_V15,
   };

    // Specify which registers are clobbered during call.
    tcg_target_call_clobber_regs = -1ull;
    for (unsigned i = 0; i < ARRAY_SIZE(unclobbered_registers); ++i) {
        tcg_regset_reset_reg(tcg_target_call_clobber_regs, unclobbered_registers[i]);
    }

    // Specify which local registers we're reserving.
    //
    // Note that we only have to specify registers that are used in the runtime,
    // and so not e.g. the register that contains AREG0, which can never be allocated.
    s->reserved_regs = 0;
    tcg_regset_set_reg(s->reserved_regs, TCG_REG_CALL_STACK);

    /* The call arguments come first, followed by the temp storage. */
    tcg_set_frame(s, TCG_REG_CALL_STACK, TCG_STATIC_CALL_ARGS_SIZE, TCG_STATIC_FRAME_SIZE);
}

/* Generate global QEMU prologue and epilogue code. */
static void tcg_target_qemu_prologue(TCGContext *s)
{
    // There's no prologue, as we're interpreted. The epilogue is where goto_ptr
    // goes if there is no next TB; it's no different from an exit_tb of 0.
    tcg_code_gen_epilogue = tcg_splitwx_to_rx(s->code_ptr);
    tcg_out_exit_tb(s, 0);
}

/*
 * Removes gen_tb_start()'s exit check, the TB's first two ops: a load from
 * env and a branch to exitreq_label if the value is negative. tb_exit_check
 * makes the check instead. Only a TB that counts instructions uses the value
 * after the branch, and it has no tb_exit_check.
 */
static void tcti_remove_exit_check_ops(TCGContext *s)
{
    TCGOp *ld = QTAILQ_FIRST(&s->ops);
    TCGOp *br = QTAILQ_NEXT(ld, link);

    g_assert(ld->opc == INDEX_op_ld &&
             arg_temp(ld->args[1]) == tcgv_ptr_temp(tcg_env) &&
             (intptr_t)ld->args[2] == TCTI_EXIT_REQUEST_OFS);
    g_assert(br->opc == INDEX_op_brcond && br->args[0] == ld->args[0] &&
             arg_label(br->args[3]) == s->exitreq_label);
    tcg_op_remove(s, br);
    tcg_op_remove(s, ld);
}

static void tcg_out_tb_start(TCGContext *s)
{
    /* Nothing from a previous (or restarted) translation may be fused. */
#ifdef TCG_HAVE_RCG
    tcti_last_rich.end = NULL;
    tcti_last_rich_br.end = NULL;
#endif
    tcti_forget_notes();
    tcti_last_sti32.end = NULL;

    /*
     * The exit check, first, so that a goto_tb or lookup_tb_predict that
     * makes the check itself can skip the gadget. tb_entry() relies on a TB
     * lacking it only if it counts instructions or has CF_NOIRQ, which no TB
     * the lookup finds has.
     */
    g_assert(!s->exitreq_label == !!(s->gen_tb->cflags & CF_NOIRQ));
    if (tcti_tb_has_exit_check(s)) {
        tcti_remove_exit_check_ops(s);
        tcg_out_gadget(s, gadget_tb_exit_check);
        tcti_out_label(s, s->exitreq_label);
        tcg_debug_assert(tcg_current_code_size(s) == TCTI_EXIT_CHECK_SIZE);
    }
}

/*
 * Nor across guest instructions: unwinding maps a helper's return address
 * to the instruction whose code contains it, which a fusion could move.
 */
static void tcti_insn_start(TCGContext *s)
{
    tcti_forget_notes();
    tcti_last_sti32.end = NULL;
}

bool tcg_target_has_memory_bswap(MemOp memop)
{
    return false;
}

/**
 * TCTI 'interpreter' bootstrap.
 */

// Store the current return address during helper calls.
__thread uintptr_t tcti_call_return_address;

/* Dispatch the bytecode stream contained in our translation buffer. */
uintptr_t QEMU_DISABLE_CFI tcg_qemu_tb_exec(CPUArchState *env, const void *v_tb_ptr)
{
    // Create our per-CPU temporary storage. TCG never reads what it didn't write,
    // so don't let the compiler clear all of it each time that we get here.
    QEMU_UNINITIALIZED
    uint64_t stack[(TCG_STATIC_CALL_ARGS_SIZE + TCG_STATIC_FRAME_SIZE) / sizeof(uint64_t)];

    // Everything the code below needs, so that it can do with a single register.
    struct {
        CPUArchState *env;
        void *sp;
        uintptr_t *return_address;
        const void *tb_ptr;
        uintptr_t return_value;
    } state = {
        .env = env,
        .sp = stack,
        .return_address = &tcti_call_return_address,
        .tb_ptr = v_tb_ptr,
    };

    // Ensure our target configuration hasn't changed.
    QEMU_BUILD_BUG_ON(TCG_AREG0 != TCG_REG_R14);
    QEMU_BUILD_BUG_ON(TCG_REG_CALL_STACK != TCG_REG_R15);

    asm volatile(
        // Our threaded-dispatch prologue needs to set up things for our machine to run.
        // This means:
        //   - Set up TCG_AREG0 (R14) to point to our architectural state.
        //   - Set up TCG_REG_CALL_STACK (R15) to point to our temporary buffer.
        //   - Point x25 to where the return address goes during helper calls.
        //   - Point x28 (our bytecode "instruction pointer") to the relevant stream address.
        "ldp x14, x15, [%[state]]\n"
        "ldp x25, x28, [%[state], #16]\n"

        // TCG's R8-R12 live in x19-x23, which our caller expects preserved.
        // Save them here rather than list them as clobbers: with every other
        // register taken, the compiler has none left for itself. The gadgets
        // keep sp balanced, and nothing below addresses memory through it.
        "stp x19, x20, [sp, #-48]!\n"
        "stp x21, x22, [sp, #16]\n"
        "str x23,      [sp, #32]\n"

        // To start our code, we'll -call- the gadget at the first bytecode pointer.
        // Note that we call/branch-with-link, here; so our TB_EXIT gadget can RET in order
        // to return to this point when things are complete.
        "ldr x27, [x28], #8\n"
        "blr x27\n"

        "ldr x23,      [sp, #32]\n"
        "ldp x21, x22, [sp, #16]\n"
        "ldp x19, x20, [sp], #48\n"

        // Finally, we'll copy out our final return value. We didn't list the register
        // with the state as clobbered, so neither the gadgets nor C code changed it;
        // or it is one of those that we just restored.
        "str x0, [%[state], #32]\n"

        :
        : [state] "r" (&state)

        // We touch _every_ one of the lower registers, as we use these to execute directly;
        // and all vector registers that a helper may touch or that we allocate.
        : "x0", "x1",  "x2",  "x3",  "x4",  "x5",  "x6",  "x7",
          "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15",

        // The gadgets may call into C.
          "x16", "x17", "x30",
          "v0",  "v1",  "v2",  "v3",  "v4",  "v5",  "v6",  "v7",
          "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23",
          "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31",

        // We also use x24 and x26-x27 for temporary values, x25 to find our
        // return address, and x28 as our bytecode pointer.
          "x24", "x25", "x26", "x27", "x28", "cc", "memory"
    );

    return state.return_value;
}


/**
 *  Disassembly output support.
 */
#include <dlfcn.h>


/* Disassemble TCI bytecode. */
int print_insn_tcti(bfd_vma addr, disassemble_info *info)
{

#ifdef TCTI_GADGET_RICH_DISASSEMBLY
    Dl_info symbol_info = {};
    char symbol_name[48] ;
#endif

    int status;
    uint64_t block;

    // Read the relevant pointer.
    status = info->read_memory_func(addr, (void *)&block, sizeof(block), info);
    if (status != 0) {
        info->memory_error_func(status, addr, info);
        return -1;
    }

#ifdef TCTI_GADGET_RICH_DISASSEMBLY
    // Most of our disassembly stream will be gadgets. Try to get their names, for nice output.
    dladdr((void *)block, &symbol_info);

    if(symbol_info.dli_sname != 0) {
        strncpy(symbol_name, symbol_info.dli_sname, sizeof(symbol_name));
        symbol_name[sizeof(symbol_name) - 1] = 0;
        info->fprintf_func(info->stream, "%s", symbol_name);
    } else {
        info->fprintf_func(info->stream, "%016" PRIx64, block);
    }

#else
    info->fprintf_func(info->stream, "%016" PRIx64, block);
#endif

    return sizeof(block);
}

/* The gadgets for guest accesses contain their slow path. */
static bool tcg_out_qemu_ld_slow_path(TCGContext *s, TCGLabelQemuLdst *l)
{
    g_assert_not_reached();
}

static bool tcg_out_qemu_st_slow_path(TCGContext *s, TCGLabelQemuLdst *l)
{
    g_assert_not_reached();
}
