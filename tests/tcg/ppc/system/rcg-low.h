/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * What boot.S and the tests share: the state that an instruction runs with, at
 * fixed addresses below 32 KiB, where every register can be loaded and stored
 * without another one for the address.
 */

#ifndef RCG_LOW_H
#define RCG_LOW_H

#ifdef __powerpc64__
#define RCG_LONG 8
#else
#define RCG_LONG 4
#endif

/* The number of FPRs and VRs that are kept: instructions use only these. */
#define RCG_NB_FPR 8

/* struct rcg_state */
#define RCG_IN          0x3000
#define RCG_OUT         0x3400
#define RCG_GPR         0
#define RCG_CR          (32 * RCG_LONG)
#define RCG_XER         (33 * RCG_LONG)
#define RCG_CTR         (34 * RCG_LONG)
#define RCG_LR          (35 * RCG_LONG)
#define RCG_PC          (36 * RCG_LONG)
#define RCG_MSR         (37 * RCG_LONG)
#define RCG_VECTOR      (38 * RCG_LONG)
#define RCG_DAR         (39 * RCG_LONG)
#define RCG_DSISR       (40 * RCG_LONG)
#define RCG_FPSCR       (42 * RCG_LONG)
#define RCG_FPR         (RCG_FPSCR + 8)
/* With what aligns it to 16 bytes: 0 or 8, as RCG_LONG is 4 or 8. */
#define RCG_VSCR        (RCG_FPR + RCG_NB_FPR * 8 + (RCG_LONG * 2 - 8))
#define RCG_VR          (RCG_VSCR + 16)
#define RCG_STATE_SIZE  (RCG_VR + RCG_NB_FPR * 16)

/* What rcg_run() keeps of its caller, and which registers it is to handle. */
#define RCG_HOST        0x3800
#define RCG_FLAGS       0x3a00
#define RCG_FLAG_FP     1
#define RCG_FLAG_VEC    2

#endif /* RCG_LOW_H */
