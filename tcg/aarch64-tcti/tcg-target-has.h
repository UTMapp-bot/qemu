/* SPDX-License-Identifier: MIT */
/*
 * Define target-specific opcode support
 * Copyright (c) 2009, 2011 Stefan Weil
 */

#ifndef TCG_TARGET_HAS_H
#define TCG_TARGET_HAS_H

#include "host/cpuinfo.h"

#define have_lse2   (cpuinfo & CPUINFO_LSE2)

//
// Optional scalar instructions. Whether an opcode is supported at all is
// declared next to its implementation, in tcg-target.c.inc.
//

#define TCG_TARGET_HAS_extr_i64_i32     0

/*
 * 128-bit guest loads and stores are one LDP/STP gadget, which is single-copy
 * atomic only with LSE2; without it, TCG splits them or calls a helper.
 */
#define TCG_TARGET_HAS_qemu_ldst_i128   (cpuinfo & CPUINFO_LSE2)

/*
 * Guest loads and stores that need ordering (x86's TSO) are LDAPR/STLR gadgets
 * instead of a barrier gadget and a plain one. An LDAPR or STLR that is
 * misaligned faults if it crosses a 16-byte boundary even with LSE2, so those
 * go to the slow path; within one it takes LSE2.
 */
#define TCG_TARGET_HAS_ordered_ldst \
    ((cpuinfo & (CPUINFO_LSE2 | CPUINFO_LRCPC)) == (CPUINFO_LSE2 | CPUINFO_LRCPC))

// We have no gadgets for the TSTEQ and TSTNE conditions.
#define TCG_TARGET_HAS_tst              0

#define TCG_TARGET_extract_valid(type, ofs, len)   1
#define TCG_TARGET_sextract_valid(type, ofs, len)  1
#define TCG_TARGET_deposit_valid(type, ofs, len)   1

#define TCG_TARGET_lea_sh_valid(type, sh)          0
#define TCG_TARGET_lea_imm_valid(type, imm)        0

/* Supported optional vector instructions. */

#define TCG_TARGET_HAS_v64              1
#define TCG_TARGET_HAS_v128             1
#define TCG_TARGET_HAS_v256             0

#define TCG_TARGET_HAS_andc_vec         1
#define TCG_TARGET_HAS_orc_vec          1
#define TCG_TARGET_HAS_nand_vec         0
#define TCG_TARGET_HAS_nor_vec          0
#define TCG_TARGET_HAS_eqv_vec          0
#define TCG_TARGET_HAS_not_vec          1
#define TCG_TARGET_HAS_neg_vec          1
#define TCG_TARGET_HAS_abs_vec          1
#define TCG_TARGET_HAS_roti_vec         0
#define TCG_TARGET_HAS_rots_vec         0
#define TCG_TARGET_HAS_rotv_vec         0
#define TCG_TARGET_HAS_shi_vec          1
#define TCG_TARGET_HAS_shs_vec          0
#define TCG_TARGET_HAS_shv_vec          1
#define TCG_TARGET_HAS_mul_vec          1
#define TCG_TARGET_HAS_sat_vec          1
#define TCG_TARGET_HAS_minmax_vec       1
#define TCG_TARGET_HAS_bitsel_vec       1
#define TCG_TARGET_HAS_cmpsel_vec       0
#define TCG_TARGET_HAS_tst_vec          0

#endif
