/* SPDX-License-Identifier: MIT */
/*
 * Target independent opcode generation functions.
 *
 * Copyright (c) 2008 Fabrice Bellard
 */

#ifndef TCG_TCG_OP_COMMON_H
#define TCG_TCG_OP_COMMON_H

#include "tcg/tcg.h"
#include "tcg/rcg.h"
#include "exec/helper-proto-common.h"
#include "exec/helper-gen-common.h"

QEMU_RET_NONNULL
TCGv_i32 tcg_constant_i32(int32_t val);
QEMU_RET_NONNULL
TCGv_i64 tcg_constant_i64(int64_t val);
QEMU_RET_NONNULL
TCGv_vaddr tcg_constant_vaddr(uintptr_t val);
QEMU_RET_NONNULL
TCGv_vec tcg_constant_vec(TCGType type, unsigned vece, int64_t val);
QEMU_RET_NONNULL
TCGv_vec tcg_constant_vec_matching(TCGv_vec match, unsigned vece, int64_t val);

QEMU_RET_NONNULL
TCGv_i128 tcg_zero_i128(void);

QEMU_RET_NONNULL
TCGv_i32 tcg_temp_new_i32(void);
QEMU_RET_NONNULL
TCGv_i64 tcg_temp_new_i64(void);
QEMU_RET_NONNULL
TCGv_ptr tcg_temp_new_ptr(void);
QEMU_RET_NONNULL
TCGv_i128 tcg_temp_new_i128(void);
QEMU_RET_NONNULL
TCGv_vec tcg_temp_new_vec(TCGType type);
QEMU_RET_NONNULL
TCGv_vec tcg_temp_new_vec_matching(TCGv_vec match);

QEMU_RET_NONNULL
TCGv_i32 tcg_global_mem_new_i32(TCGv_ptr reg, intptr_t off, const char *name);
QEMU_RET_NONNULL
TCGv_i64 tcg_global_mem_new_i64(TCGv_ptr reg, intptr_t off, const char *name);
QEMU_RET_NONNULL
TCGv_ptr tcg_global_mem_new_ptr(TCGv_ptr reg, intptr_t off, const char *name);

/* Generic ops.  */
static inline void tcg_gen_insn_start(uint64_t pc, uint64_t a1,
                                      uint64_t a2)
{
    TCGOp *op = tcg_emit_op(INDEX_op_insn_start, INSN_START_WORDS);
    tcg_set_insn_start_param(op, 0, pc);
    tcg_set_insn_start_param(op, 1, a1);
    tcg_set_insn_start_param(op, 2, a2);
}

QEMU_ARG_NONNULL void gen_set_label(TCGLabel *l);
QEMU_ARG_NONNULL void tcg_gen_br(TCGLabel *l);
void tcg_gen_mb(TCGBar);

#ifdef TCG_HAVE_RCG
/* The gadget may raise an exception: every global must be in memory. */
#define TCG_RICH_MAY_FAULT  1
/*
 * All that the gadget does is write its outputs, so that it can go if nothing
 * reads them: for flags that are often overwritten before they are read.
 */
#define TCG_RICH_PURE       2
/*
 * From this bit up, for tcg_gen_rich_pair(): how many words are those of the
 * first instruction, plus one.
 */
#define TCG_RICH_FIRST_SHIFT 8

/**
 * tcg_gen_rich() - output an RCG gadget
 * @gadget: the gadget
 * @words: its operand words, which are copied
 * @nb_words: how many
 * @flags: TCG_RICH_*
 * @outs: the globals it writes whole, in env, of any type
 * @nb_outs: how many
 * @ins: the globals it reads, in env, including any of @outs it reads or
 *       writes only part of
 * @nb_ins: how many
 *
 * The gadget does a whole guest instruction. It touches no globals but
 * those listed, which must be direct, and clobbers the registers a helper
 * call does. With TCG_RICH_MAY_FAULT, before the last point at which it
 * may fault it writes no global and no guest memory except what TCG's ops
 * would also have written by then, such as the low half of a 32-byte
 * store, which the instruction writes again when retried. A fault then
 * leaves the guest as TCG's would. Call only while tcg_rcg_active().
 */
void tcg_gen_rich(const void *gadget, const uint64_t *words,
                  unsigned nb_words, unsigned flags,
                  TCGTemp **outs, unsigned nb_outs,
                  TCGTemp **ins, unsigned nb_ins);

/**
 * tcg_gen_rich_mo() - order guest memory for an RCG gadget
 * @type: the TCG_MO_* that TCG ops for the gadget's accesses would need
 *
 * Emits the barrier TCG would emit before those accesses and returns
 * false. Where tcg_ldst_ordered() holds, TCTI uses acquire loads and
 * release stores instead: this emits nothing and returns true, and the
 * caller must use the gadget's ordered twin. Either way, a gadget with
 * more than one access must order them among themselves as TCG's barriers
 * between them would. The exception is the two 16-byte halves of a 32-byte
 * access: TCG orders them, but x86 does not promise that, so one LDP or STP
 * may do both.
 */
bool tcg_gen_rich_mo(TCGBar type);

/**
 * tcg_rich_access() - whether an RCG gadget can access guest memory
 * @memop: the access's MemOp
 * @align: set to whether the gadget must send a misaligned address to its
 *         slow path, whose helper raises a fault for it or takes care of its
 *         atomicity
 *
 * An access needs LSE2 if all of 16 bytes have to be single-copy atomic.
 */
bool tcg_rich_access(MemOp memop, bool *align);

/*
 * The gadget that the code each way of a branch must start with for a jumps
 * gadget to be used: an add of a constant to a 64-bit or a 32-bit global, or
 * none, then goto_tb.
 */
typedef enum RCGJumpsStart {
    RCG_JUMPS_ADDI_GOTO_TB,
    RCG_JUMPS_ADDI32_GOTO_TB,
    RCG_JUMPS_GOTO_TB,
} RCGJumpsStart;

/*
 * Where a gadget branches to if its condition holds; and the jumps gadget,
 * which also jumps each way, or NULL, with what each way must start with.
 */
typedef struct RCGBranch {
    TCGLabel *label;
    const void *jumps;
    RCGJumpsStart start;
} RCGBranch;

/**
 * tcg_gen_rich_br() - output an RCG gadget that may branch
 * @gadget: the gadget
 * @words: its operand words, which are copied
 * @nb_words: how many
 * @br: where it branches to
 * @outs: the globals it writes, as for tcg_gen_rich()
 * @nb_outs: how many
 * @ins: the globals it reads, as for tcg_gen_rich()
 * @nb_ins: how many
 *
 * As tcg_gen_rich() with no flags, but the gadget may branch to @br->label,
 * so it ends a basic block as brcond does: every global is synced before it. It
 * must not raise an exception, except as tcg_gen_rich_br_join() allows.
 *
 * TCTI may emit @br->jumps instead when the code at the label and the code
 * after this op both start as @br->start says. That gadget takes the same
 * words, and does the branch and that start's work for the way it goes in one
 * dispatch.
 */
void tcg_gen_rich_br(const void *gadget, const uint64_t *words,
                     unsigned nb_words, const RCGBranch *br,
                     TCGTemp **outs, unsigned nb_outs,
                     TCGTemp **ins, unsigned nb_ins);

/**
 * tcg_rich_gadget() - the gadget of a rich op
 * @op: an op, or NULL
 *
 * Returns @op's gadget if @op is a rich op (not rich_br), else NULL.
 */
const void *tcg_rich_gadget(TCGOp *op);

/**
 * tcg_gen_rich_br_join() - output an RCG gadget that may branch, in place
 * of an earlier rich op
 * @prev: a rich op
 * @gadget, @words, @nb_words, @br, @outs, @nb_outs, @ins, @nb_ins:
 *       as for tcg_gen_rich_br()
 *
 * As tcg_gen_rich_br(), but the gadgets first do @prev's work, and
 * @prev is removed. They take @prev's words, then @words. The op writes
 * @prev's outputs and @outs, and reads @prev's inputs and @ins. Nothing
 * emitted between @prev and this call may read or write those globals,
 * apart from discards.
 *
 * The op takes @prev's place, so it belongs to @prev's instruction and runs
 * before the ops that followed @prev, such as discards. If @prev has
 * TCG_RICH_MAY_FAULT, the op may fault as @prev may. Before the last point
 * at which it may fault, it writes only what @prev may write before it
 * faults, and every global is synced before it, so a fault leaves the
 * guest as a fault in @prev would.
 */
void tcg_gen_rich_br_join(TCGOp *prev, const void *gadget,
                          const uint64_t *words, unsigned nb_words,
                          const RCGBranch *br,
                          TCGTemp **outs, unsigned nb_outs,
                          TCGTemp **ins, unsigned nb_ins);

/**
 * tcg_gen_rich_join() - output an RCG gadget in place of an earlier rich op
 * @prev: a rich op
 * @gadget, @words, @nb_words, @outs, @nb_outs, @ins, @nb_ins: as for
 *       tcg_gen_rich()
 *
 * As tcg_gen_rich_br_join(), for a gadget that does not branch. Only @prev
 * may fault: what @gadget does after that must not.
 */
void tcg_gen_rich_join(TCGOp *prev, const void *gadget,
                       const uint64_t *words, unsigned nb_words,
                       TCGTemp **outs, unsigned nb_outs,
                       TCGTemp **ins, unsigned nb_ins);

/**
 * tcg_gen_rich_pair() - output an RCG gadget for two instructions, in place
 * of the rich op of the first
 * @prev: a rich op
 * @insn_start: the insn_start of the instruction after that of @prev
 * @gadget, @words, @nb_words, @flags, @outs, @nb_outs, @ins, @nb_ins: as for
 *       tcg_gen_rich(), without TCG_RICH_PURE
 *
 * As tcg_gen_rich_join(), but the second instruction may fault as well:
 * then the gadget has written all that the first does, and its return address
 * is after all the words, while it is after those of @prev if the first
 * faults. The op belongs to both instructions, up to the last word of @prev
 * to the first. Nothing but discards may be between @prev and @insn_start,
 * and nothing after that.
 */
void tcg_gen_rich_pair(TCGOp *prev, TCGOp *insn_start, const void *gadget,
                       const uint64_t *words, unsigned nb_words,
                       unsigned flags,
                       TCGTemp **outs, unsigned nb_outs,
                       TCGTemp **ins, unsigned nb_ins);
#endif

/**
 * tcg_gen_exit_tb() - output exit_tb TCG operation
 * @tb: The TranslationBlock from which we are exiting
 * @idx: Direct jump slot index, or exit request
 *
 * See tcg/README for more info about this TCG operation.
 * See also tcg.h and the block comment above TB_EXIT_MASK.
 *
 * For a normal exit from the TB, back to the main loop, @tb should
 * be NULL and @idx should be 0.  Otherwise, @tb should be valid and
 * @idx should be one of the TB_EXIT_ values.
 */
void tcg_gen_exit_tb(const TranslationBlock *tb, unsigned idx);

/**
 * tcg_gen_goto_tb() - output goto_tb TCG operation
 * @idx: Direct jump slot index (0 or 1)
 *
 * See tcg/README for more info about this TCG operation.
 *
 * NOTE: In system emulation, direct jumps with goto_tb are only safe within
 * the pages this TB resides in because we don't take care of direct jumps when
 * address mapping changes, e.g. in tlb_flush(). In user mode, there's only a
 * static address translation, so the destination address is always valid, TBs
 * are always invalidated properly, and direct jumps are reset when mapping
 * changes.
 */
void tcg_gen_goto_tb(unsigned idx);

/**
 * tcg_gen_lookup_and_goto_ptr() - look up the current TB, jump to it if valid
 * @addr: Guest address of the target TB
 *
 * If the TB is not valid, jump to the epilogue.
 *
 * This operation is optional. If the TCG backend does not implement goto_ptr,
 * this op is equivalent to calling tcg_gen_exit_tb() with 0 as the argument.
 */
void tcg_gen_lookup_and_goto_ptr(void);

/**
 * tcg_gen_goto_ptr() - jump to a TB which the front end looked up
 * @ptr: its TranslationBlock.tc.ptr
 */
void tcg_gen_goto_ptr(TCGv_ptr ptr);

void tcg_gen_plugin_cb(unsigned from);
QEMU_ARG_NONNULL
void tcg_gen_plugin_mem_cb(TCGv_i64 addr, unsigned meminfo);

/*
 * Construct operations from templates.
 */

#define DEF1(NAME, T1) \
    QEMU_ARG_NONNULL void glue(glue(tcg_gen_,NAME),TExt)(T1);
#define DEF2(NAME, T1, T2) \
    QEMU_ARG_NONNULL void glue(glue(tcg_gen_,NAME),TExt)(T1, T2);
#define DEF3(NAME, T1, T2, T3) \
    QEMU_ARG_NONNULL void glue(glue(tcg_gen_,NAME),TExt)(T1, T2, T3);
#define DEF4(NAME, T1, T2, T3, T4) \
    QEMU_ARG_NONNULL void glue(glue(tcg_gen_,NAME),TExt)(T1, T2, T3, T4);
#define DEF5(NAME, T1, T2, T3, T4, T5) \
    QEMU_ARG_NONNULL void glue(glue(tcg_gen_,NAME),TExt)(T1, T2, T3, T4, T5);
#define DEF6(NAME, T1, T2, T3, T4, T5, T6) \
    QEMU_ARG_NONNULL void glue(glue(tcg_gen_,NAME),TExt)(T1, T2, T3, T4, T5, T6);
#define DEF7(NAME, T1, T2, T3, T4, T5, T6, T7) \
    QEMU_ARG_NONNULL void glue(glue(tcg_gen_,NAME),TExt)(T1, T2, T3, T4, T5, T6, T7);

#define TCGV  glue(TCGv,TExt)
#define TExt  _i32
#define TINT  int32_t

#include "tcg-op-def.h.inc"

#undef TExt
#undef TINT

#define TExt  _i64
#define TINT  int64_t

#include "tcg-op-def.h.inc"

#undef TExt
#undef TINT
#undef TCGV

#undef DEF1
#undef DEF2
#undef DEF3
#undef DEF4
#undef DEF5
#undef DEF6
#undef DEF7

/* 32 bit ops */

QEMU_ARG_NONNULL
void tcg_gen_mulsu2_i32(TCGv_i32 rl, TCGv_i32 rh, TCGv_i32 arg1, TCGv_i32 arg2);
QEMU_ARG_NONNULL
void tcg_gen_bswap32_i32(TCGv_i32 ret, TCGv_i32 arg);
QEMU_ARG_NONNULL
void tcg_gen_hswap_i32(TCGv_i32 ret, TCGv_i32 arg);
QEMU_ARG_NONNULL
void tcg_gen_revbit32_i32(TCGv_i32 ret, TCGv_i32 arg);

/* 64 bit ops */

QEMU_ARG_NONNULL
void tcg_gen_addN_i64(int n, TCGv_i64 *r, TCGv_i64 *a, TCGv_i64 *b);
QEMU_ARG_NONNULL
void tcg_gen_mulsu2_i64(TCGv_i64 rl, TCGv_i64 rh, TCGv_i64 arg1, TCGv_i64 arg2);
QEMU_ARG_NONNULL
void tcg_gen_ext32s_i64(TCGv_i64 ret, TCGv_i64 arg);
QEMU_ARG_NONNULL
void tcg_gen_ext32u_i64(TCGv_i64 ret, TCGv_i64 arg);
QEMU_ARG_NONNULL
void tcg_gen_bswap32_i64(TCGv_i64 ret, TCGv_i64 arg, unsigned flags);
QEMU_ARG_NONNULL
void tcg_gen_bswap64_i64(TCGv_i64 ret, TCGv_i64 arg);
QEMU_ARG_NONNULL
void tcg_gen_hswap_i64(TCGv_i64 ret, TCGv_i64 arg);
QEMU_ARG_NONNULL
void tcg_gen_wswap_i64(TCGv_i64 ret, TCGv_i64 arg);
QEMU_ARG_NONNULL
void tcg_gen_revbit32_i64(TCGv_i64 ret, TCGv_i64 arg, unsigned flags);
QEMU_ARG_NONNULL
void tcg_gen_revbit64_i64(TCGv_i64 ret, TCGv_i64 arg);

QEMU_ARG_NONNULL
void tcg_gen_st32_i64(TCGv_i64 arg1, TCGv_ptr arg2, tcg_target_long offset);

QEMU_ARG_NONNULL
void tcg_gen_ld32u_i64(TCGv_i64 ret, TCGv_ptr arg2, tcg_target_long offset);
QEMU_ARG_NONNULL
void tcg_gen_ld32s_i64(TCGv_i64 ret, TCGv_ptr arg2, tcg_target_long offset);

/* Size changing operations.  */

QEMU_ARG_NONNULL
void tcg_gen_extu_i32_i64(TCGv_i64 ret, TCGv_i32 arg);
QEMU_ARG_NONNULL
void tcg_gen_ext_i32_i64(TCGv_i64 ret, TCGv_i32 arg);
QEMU_ARG_NONNULL
void tcg_gen_concat_i32_i64(TCGv_i64 dest, TCGv_i32 low, TCGv_i32 high);
QEMU_ARG_NONNULL
void tcg_gen_extrl_i64_i32(TCGv_i32 ret, TCGv_i64 arg);
QEMU_ARG_NONNULL
void tcg_gen_extrh_i64_i32(TCGv_i32 ret, TCGv_i64 arg);
QEMU_ARG_NONNULL
void tcg_gen_extr_i64_i32(TCGv_i32 lo, TCGv_i32 hi, TCGv_i64 arg);
QEMU_ARG_NONNULL
void tcg_gen_extr32_i64(TCGv_i64 lo, TCGv_i64 hi, TCGv_i64 arg);
QEMU_ARG_NONNULL
void tcg_gen_concat32_i64(TCGv_i64 ret, TCGv_i64 lo, TCGv_i64 hi);

QEMU_ARG_NONNULL
void tcg_gen_extr_i128_i64(TCGv_i64 lo, TCGv_i64 hi, TCGv_i128 arg);
QEMU_ARG_NONNULL
void tcg_gen_concat_i64_i128(TCGv_i128 ret, TCGv_i64 lo, TCGv_i64 hi);

/* 128 bit ops */

QEMU_ARG_NONNULL
void tcg_gen_mov_i128(TCGv_i128 dst, TCGv_i128 src);
QEMU_ARG_NONNULL
void tcg_gen_ld_i128(TCGv_i128 ret, TCGv_ptr base, tcg_target_long offset);
QEMU_ARG_NONNULL
void tcg_gen_st_i128(TCGv_i128 val, TCGv_ptr base, tcg_target_long offset);

QEMU_ARG_NONNULL
void tcg_gen_qemu_ld_chk_i128(TCGv_i128, TCGTemp *, TCGArg, MemOp, TCGType);
QEMU_ARG_NONNULL
void tcg_gen_qemu_st_chk_i128(TCGv_i128, TCGTemp *, TCGArg, MemOp, TCGType);
QEMU_ARG_NONNULL
void tcg_gen_qemu_ld_chk_vec(TCGv_vec, TCGTemp *, TCGArg, MemOp, TCGType);
QEMU_ARG_NONNULL
void tcg_gen_qemu_st_chk_vec(TCGv_vec, TCGTemp *, TCGArg, MemOp, TCGType);

QEMU_ARG_NONNULL
void tcg_gen_atomic_cmpxchg_chk_i128(TCGv_i128, TCGTemp *, TCGv_i128,
                                     TCGv_i128, TCGArg, MemOp, TCGType);
QEMU_ARG_NONNULL
void tcg_gen_nonatomic_cmpxchg_chk_i128(TCGv_i128, TCGTemp *, TCGv_i128,
                                        TCGv_i128, TCGArg, MemOp, TCGType);
QEMU_ARG_NONNULL
void tcg_gen_atomic_xchg_chk_i128(TCGv_i128, TCGTemp *, TCGv_i128,
                                  TCGArg, MemOp, TCGType);
QEMU_ARG_NONNULL
void tcg_gen_atomic_fetch_and_chk_i128(TCGv_i128, TCGTemp *, TCGv_i128,
                                       TCGArg, MemOp, TCGType);
QEMU_ARG_NONNULL
void tcg_gen_atomic_fetch_or_chk_i128(TCGv_i128, TCGTemp *, TCGv_i128,
                                      TCGArg, MemOp, TCGType);

/* Vector ops */

QEMU_ARG_NONNULL
void tcg_gen_mov_vec(TCGv_vec, TCGv_vec);
QEMU_ARG_NONNULL
void tcg_gen_dup_i32_vec(unsigned vece, TCGv_vec, TCGv_i32);
QEMU_ARG_NONNULL
void tcg_gen_dup_i64_vec(unsigned vece, TCGv_vec, TCGv_i64);
QEMU_ARG_NONNULL
void tcg_gen_dup_mem_vec(unsigned vece, TCGv_vec, TCGv_ptr, tcg_target_long);
QEMU_ARG_NONNULL
void tcg_gen_dupi_vec(unsigned vece, TCGv_vec, uint64_t);
QEMU_ARG_NONNULL
void tcg_gen_add_vec(unsigned vece, TCGv_vec r, TCGv_vec a, TCGv_vec b);
QEMU_ARG_NONNULL
void tcg_gen_sub_vec(unsigned vece, TCGv_vec r, TCGv_vec a, TCGv_vec b);
QEMU_ARG_NONNULL
void tcg_gen_mul_vec(unsigned vece, TCGv_vec r, TCGv_vec a, TCGv_vec b);
QEMU_ARG_NONNULL
void tcg_gen_and_vec(unsigned vece, TCGv_vec r, TCGv_vec a, TCGv_vec b);
QEMU_ARG_NONNULL
void tcg_gen_or_vec(unsigned vece, TCGv_vec r, TCGv_vec a, TCGv_vec b);
QEMU_ARG_NONNULL
void tcg_gen_xor_vec(unsigned vece, TCGv_vec r, TCGv_vec a, TCGv_vec b);
QEMU_ARG_NONNULL
void tcg_gen_andc_vec(unsigned vece, TCGv_vec r, TCGv_vec a, TCGv_vec b);
QEMU_ARG_NONNULL
void tcg_gen_orc_vec(unsigned vece, TCGv_vec r, TCGv_vec a, TCGv_vec b);
QEMU_ARG_NONNULL
void tcg_gen_nand_vec(unsigned vece, TCGv_vec r, TCGv_vec a, TCGv_vec b);
QEMU_ARG_NONNULL
void tcg_gen_nor_vec(unsigned vece, TCGv_vec r, TCGv_vec a, TCGv_vec b);
QEMU_ARG_NONNULL
void tcg_gen_eqv_vec(unsigned vece, TCGv_vec r, TCGv_vec a, TCGv_vec b);
QEMU_ARG_NONNULL
void tcg_gen_not_vec(unsigned vece, TCGv_vec r, TCGv_vec a);
QEMU_ARG_NONNULL
void tcg_gen_neg_vec(unsigned vece, TCGv_vec r, TCGv_vec a);
QEMU_ARG_NONNULL
void tcg_gen_abs_vec(unsigned vece, TCGv_vec r, TCGv_vec a);
QEMU_ARG_NONNULL
void tcg_gen_ssadd_vec(unsigned vece, TCGv_vec r, TCGv_vec a, TCGv_vec b);
QEMU_ARG_NONNULL
void tcg_gen_usadd_vec(unsigned vece, TCGv_vec r, TCGv_vec a, TCGv_vec b);
QEMU_ARG_NONNULL
void tcg_gen_sssub_vec(unsigned vece, TCGv_vec r, TCGv_vec a, TCGv_vec b);
QEMU_ARG_NONNULL
void tcg_gen_ussub_vec(unsigned vece, TCGv_vec r, TCGv_vec a, TCGv_vec b);
QEMU_ARG_NONNULL
void tcg_gen_smin_vec(unsigned vece, TCGv_vec r, TCGv_vec a, TCGv_vec b);
QEMU_ARG_NONNULL
void tcg_gen_umin_vec(unsigned vece, TCGv_vec r, TCGv_vec a, TCGv_vec b);
QEMU_ARG_NONNULL
void tcg_gen_smax_vec(unsigned vece, TCGv_vec r, TCGv_vec a, TCGv_vec b);
QEMU_ARG_NONNULL
void tcg_gen_umax_vec(unsigned vece, TCGv_vec r, TCGv_vec a, TCGv_vec b);

QEMU_ARG_NONNULL
void tcg_gen_shli_vec(unsigned vece, TCGv_vec r, TCGv_vec a, int64_t i);
QEMU_ARG_NONNULL
void tcg_gen_shri_vec(unsigned vece, TCGv_vec r, TCGv_vec a, int64_t i);
QEMU_ARG_NONNULL
void tcg_gen_sari_vec(unsigned vece, TCGv_vec r, TCGv_vec a, int64_t i);
QEMU_ARG_NONNULL
void tcg_gen_rotli_vec(unsigned vece, TCGv_vec r, TCGv_vec a, int64_t i);
QEMU_ARG_NONNULL
void tcg_gen_rotri_vec(unsigned vece, TCGv_vec r, TCGv_vec a, int64_t i);

QEMU_ARG_NONNULL
void tcg_gen_shls_vec(unsigned vece, TCGv_vec r, TCGv_vec a, TCGv_i32 s);
QEMU_ARG_NONNULL
void tcg_gen_shrs_vec(unsigned vece, TCGv_vec r, TCGv_vec a, TCGv_i32 s);
QEMU_ARG_NONNULL
void tcg_gen_sars_vec(unsigned vece, TCGv_vec r, TCGv_vec a, TCGv_i32 s);
QEMU_ARG_NONNULL
void tcg_gen_rotls_vec(unsigned vece, TCGv_vec r, TCGv_vec a, TCGv_i32 s);

QEMU_ARG_NONNULL
void tcg_gen_shlv_vec(unsigned vece, TCGv_vec r, TCGv_vec a, TCGv_vec s);
QEMU_ARG_NONNULL
void tcg_gen_shrv_vec(unsigned vece, TCGv_vec r, TCGv_vec a, TCGv_vec s);
QEMU_ARG_NONNULL
void tcg_gen_sarv_vec(unsigned vece, TCGv_vec r, TCGv_vec a, TCGv_vec s);
QEMU_ARG_NONNULL
void tcg_gen_rotlv_vec(unsigned vece, TCGv_vec r, TCGv_vec a, TCGv_vec s);
QEMU_ARG_NONNULL
void tcg_gen_rotrv_vec(unsigned vece, TCGv_vec r, TCGv_vec a, TCGv_vec s);

QEMU_ARG_NONNULL
void tcg_gen_cmp_vec(TCGCond cond, unsigned vece, TCGv_vec r,
                     TCGv_vec a, TCGv_vec b);

QEMU_ARG_NONNULL
void tcg_gen_bitsel_vec(unsigned vece, TCGv_vec r, TCGv_vec a,
                        TCGv_vec b, TCGv_vec c);
QEMU_ARG_NONNULL
void tcg_gen_cmpsel_vec(TCGCond cond, unsigned vece, TCGv_vec r,
                        TCGv_vec a, TCGv_vec b, TCGv_vec c, TCGv_vec d);

/*
 * Look up bytes in a table of two V128: byte i of @r is byte idx[i] of @a if
 * that is below 16, byte idx[i] - 16 of @b if it is below 32, and otherwise 0.
 * Bytes are counted in host memory order.  Not every host has this, and there
 * is no expansion with other ops: use it only where tcg_can_emit_vec_op()
 * accepts INDEX_op_tbl_vec with TCG_TYPE_V128 and MO_8.
 */
QEMU_ARG_NONNULL
void tcg_gen_tbl_vec(TCGv_vec r, TCGv_vec a, TCGv_vec b, TCGv_vec idx);

/*
 * r = the smallest element of a, unsigned.  For a V64 and MO_64 that is a
 * itself.  Not every host has this: use it only where tcg_can_emit_vec_op()
 * accepts INDEX_op_uminv_vec with the type and vece.
 */
QEMU_ARG_NONNULL
void tcg_gen_uminv_vec(unsigned vece, TCGv_i64 r, TCGv_vec a);

/*
 * IEEE binary floating point on the host's FPU, element by element: doubles
 * for MO_64 and singles for MO_32.  Results are rounded to nearest even, and
 * subnormal numbers are neither flushed nor treated as zero.  Host exception
 * flags are not reported, and what a NaN operand or an invalid operation
 * gives depends on the host: the front end must look at the values where that
 * matters.  Not every host has these, and there is no expansion with other
 * ops: use them only where tcg_can_emit_vec_op() accepts the opcode
 * (fp1_vec, fp2_vec and fpmadd_vec come together).
 */
typedef enum TCGFpOp1 {
    TCG_FP_SQRT,
    TCG_FP_TO_SINT,     /* round toward zero, saturate; NaN gives 0 */
    TCG_FP_TO_UINT,
    TCG_FP_FROM_SINT,
    TCG_FP_FROM_UINT,
    TCG_FP_F64_TO_F32,  /* V64 and MO_64 only; the single is in the low half */
    TCG_FP_F32_TO_F64,
    TCG_FP_ROUND_NEAREST,       /* to an integer; ties to even */
    TCG_FP_ROUND_ZERO,
    TCG_FP_ROUND_UP,
    TCG_FP_ROUND_DOWN,
} TCGFpOp1;

typedef enum TCGFpOp2 {
    TCG_FP_ADD,
    TCG_FP_SUB,
    TCG_FP_MUL,
    TCG_FP_DIV,
    TCG_FP_MAX,         /* -0 is less than +0 */
    TCG_FP_MIN,
    /* -1 for true, 0 for false, which it is with a NaN */
    TCG_FP_CMP_EQ,
    TCG_FP_CMP_GE,
    TCG_FP_CMP_GT,
    TCG_FP_CMP_ABS_GT,  /* |a| > |b| */
} TCGFpOp2;

/* a * b + c with one rounding */
typedef enum TCGFpMaddFlags {
    TCG_FP_NEG_C = 1,       /* negate c first */
    TCG_FP_NEG_RESULT = 2,  /* negate the rounded result */
} TCGFpMaddFlags;

QEMU_ARG_NONNULL
void tcg_gen_fp1_vec(TCGFpOp1 op, unsigned vece, TCGv_vec r, TCGv_vec a);
QEMU_ARG_NONNULL
void tcg_gen_fp2_vec(TCGFpOp2 op, unsigned vece, TCGv_vec r,
                     TCGv_vec a, TCGv_vec b);
QEMU_ARG_NONNULL
void tcg_gen_fpmadd_vec(unsigned flags, unsigned vece, TCGv_vec r,
                        TCGv_vec a, TCGv_vec b, TCGv_vec c);

QEMU_ARG_NONNULL
void tcg_gen_ld_vec(TCGv_vec r, TCGv_ptr base, TCGArg offset);
QEMU_ARG_NONNULL
void tcg_gen_st_vec(TCGv_vec r, TCGv_ptr base, TCGArg offset);
QEMU_ARG_NONNULL
void tcg_gen_stl_vec(TCGv_vec r, TCGv_ptr base, TCGArg offset, TCGType t);

/* Host pointer ops */

TCGv_ptr tcg_constant_ptr_int(intptr_t x);
#define tcg_constant_ptr(X)  tcg_constant_ptr_int((intptr_t)(X))

QEMU_ARG_NONNULL void tcg_gen_ld_ptr(TCGv_ptr r, TCGv_ptr a, intptr_t o);
QEMU_ARG_NONNULL void tcg_gen_st_ptr(TCGv_ptr r, TCGv_ptr a, intptr_t o);
QEMU_ARG_NONNULL void tcg_gen_discard_ptr(TCGv_ptr a);
QEMU_ARG_NONNULL void tcg_gen_add_ptr(TCGv_ptr r, TCGv_ptr a, TCGv_ptr b);
QEMU_ARG_NONNULL void tcg_gen_addi_ptr(TCGv_ptr r, TCGv_ptr a, intptr_t b);
QEMU_ARG_NONNULL void tcg_gen_mov_ptr(TCGv_ptr d, TCGv_ptr s);
QEMU_ARG_NONNULL void tcg_gen_movi_ptr(TCGv_ptr d, intptr_t s);
QEMU_ARG_NONNULL void tcg_gen_brcondi_ptr(TCGCond cond, TCGv_ptr a,
                                          intptr_t b, TCGLabel *label);
QEMU_ARG_NONNULL void tcg_gen_ext_i32_ptr(TCGv_ptr r, TCGv_i32 a);
QEMU_ARG_NONNULL void tcg_gen_trunc_i64_ptr(TCGv_ptr r, TCGv_i64 a);
QEMU_ARG_NONNULL void tcg_gen_extu_ptr_i64(TCGv_i64 r, TCGv_ptr a);
QEMU_ARG_NONNULL void tcg_gen_trunc_ptr_i32(TCGv_i32 r, TCGv_ptr a);

#endif /* TCG_TCG_OP_COMMON_H */
