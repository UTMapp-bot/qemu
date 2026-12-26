/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Start-up code, exceptions and rcg_run() for tests on bare PowerPC machines:
 * a 32-bit CPU on 40p, which starts in its ROM, or a 64-bit one on pseries,
 * which starts at 0x100 and prints and exits with hypercalls.
 */

#include "rcg-low.h"

#ifdef __powerpc64__
#define LDL     ld
#define STL     std
#define RFI     rfid
#define MTMSR   mtmsrd
#define MSR_ME  0x1000
#else
#define LDL     lwz
#define STL     stw
#define RFI     rfi
#define MTMSR   mtmsr
#endif
#define MSR_FP  0x2000

#ifdef __powerpc64__
        .abiversion 2
#endif

        /* The exceptions: the low 12 KiB are theirs. */
        .section .vectors, "ax"
        .macro  vector n
        .org    \n
        STL     1, RCG_OUT + RCG_GPR + 1 * RCG_LONG(0)
        li      1, \n
        b       exception
        .endm

#ifdef __powerpc64__
        .org    0x100
        b       start
#endif
        .irp    n, 0x200, 0x300, 0x380, 0x400, 0x480, 0x500, 0x600, 0x700, \
                0x800, 0x900, 0xa00, 0xb00, 0xc00, 0xd00, 0xe00, 0xe40, \
                0xf00, 0xf20, 0xf40, 0xf60, 0xf80, 0x1000, 0x1100, 0x1200, \
                0x1300, 0x1400, 0x1500, 0x1600, 0x1700
        vector  \n
        .endr

        .text
exception:
        STL     1, RCG_OUT + RCG_VECTOR(0)
        STL     0, RCG_OUT + RCG_GPR(0)
        .irp    r, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, \
                19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31
        STL     \r, RCG_OUT + RCG_GPR + \r * RCG_LONG(0)
        .endr
        mfcr    3
        STL     3, RCG_OUT + RCG_CR(0)
        mfxer   3
        STL     3, RCG_OUT + RCG_XER(0)
        mfctr   3
        STL     3, RCG_OUT + RCG_CTR(0)
        mflr    3
        STL     3, RCG_OUT + RCG_LR(0)
        mfspr   3, 26                   /* SRR0 */
        STL     3, RCG_OUT + RCG_PC(0)
        mfspr   3, 27                   /* SRR1 */
        STL     3, RCG_OUT + RCG_MSR(0)
        mfspr   3, 19                   /* DAR */
        STL     3, RCG_OUT + RCG_DAR(0)
        mfspr   3, 18                   /* DSISR */
        STL     3, RCG_OUT + RCG_DSISR(0)
        LDL     3, RCG_HOST + 37 * RCG_LONG(0)
        MTMSR   3
        isync
        lwz     4, RCG_FLAGS(0)
        andi.   5, 4, RCG_FLAG_FP
        beq     1f
        .irp    r, 0, 1, 2, 3, 4, 5, 6, 7
        stfd    \r, RCG_OUT + RCG_FPR + \r * 8(0)
        .endr
        mffs    0
        stfd    0, RCG_OUT + RCG_FPSCR(0)
1:      andi.   5, 4, RCG_FLAG_VEC
        beq     1f
        .irp    r, 0, 1, 2, 3, 4, 5, 6, 7
        li      5, RCG_OUT + RCG_VR + \r * 16
        stvx    \r, 0, 5
        .endr
        mfvscr  0
        li      5, RCG_OUT + RCG_VSCR
        stvx    0, 0, 5
1:
        .irp    r, 1, 2, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, \
                26, 27, 28, 29, 30, 31
        LDL     \r, RCG_HOST + \r * RCG_LONG(0)
        .endr
        LDL     3, RCG_HOST + 32 * RCG_LONG(0)
        mtcr    3
        LDL     3, RCG_HOST + 33 * RCG_LONG(0)
        mtlr    3
        blr

/*
 * void rcg_run(void): loads the registers from RCG_IN and goes to its pc with
 * its MSR. The next exception, usually from a trap after the instruction,
 * stores them to RCG_OUT and returns from here.
 */
        .globl  rcg_run
rcg_run:
        .irp    r, 1, 2, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, \
                26, 27, 28, 29, 30, 31
        STL     \r, RCG_HOST + \r * RCG_LONG(0)
        .endr
        mfcr    3
        STL     3, RCG_HOST + 32 * RCG_LONG(0)
        mflr    3
        STL     3, RCG_HOST + 33 * RCG_LONG(0)
        mfmsr   3
        STL     3, RCG_HOST + 37 * RCG_LONG(0)
        lwz     4, RCG_FLAGS(0)
        andi.   5, 4, RCG_FLAG_FP
        beq     1f
        lfd     0, RCG_IN + RCG_FPSCR(0)
        mtfsf   0xff, 0
        .irp    r, 0, 1, 2, 3, 4, 5, 6, 7
        lfd     \r, RCG_IN + RCG_FPR + \r * 8(0)
        .endr
1:      andi.   5, 4, RCG_FLAG_VEC
        beq     1f
        li      5, RCG_IN + RCG_VSCR
        lvx     0, 0, 5
        mtvscr  0
        .irp    r, 0, 1, 2, 3, 4, 5, 6, 7
        li      5, RCG_IN + RCG_VR + \r * 16
        lvx     \r, 0, 5
        .endr
1:
        LDL     3, RCG_IN + RCG_CR(0)
        mtcr    3
        LDL     3, RCG_IN + RCG_XER(0)
        mtxer   3
        LDL     3, RCG_IN + RCG_CTR(0)
        mtctr   3
        LDL     3, RCG_IN + RCG_LR(0)
        mtlr    3
        LDL     3, RCG_IN + RCG_PC(0)
        mtspr   26, 3
        LDL     3, RCG_IN + RCG_MSR(0)
        mtspr   27, 3
        .irp    r, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, \
                17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31
        LDL     \r, RCG_IN + RCG_GPR + \r * RCG_LONG(0)
        .endr
        RFI

start:
#ifdef __powerpc64__
        bcl     20, 31, 1f
1:      mflr    3
        ld      1, stack - 1b(3)
        ld      12, main_address - 1b(3)
        /* 64-bit mode, and FP and AltiVec, which each CPU here has. */
        li      4, 1
        rldicr  4, 4, 63, 0
        oris    4, 4, 0x0200
        ori     4, 4, MSR_FP | MSR_ME
        mtmsrd  4
        isync
        mtctr   12
        bctrl
        b       .
        .balign 8
stack:
        .quad   stack_top
main_address:
        .quad   test_main

/* long hcall(r3, ...): the hypercall r3 returns r3, and r4 through out4 */
        .globl  hcall
hcall:
        sc      1
        lis     11, out4@h
        ori     11, 11, out4@l
        std     4, 0(11)
        blr
#else
        lis     1, stack_top@ha
        addi    1, 1, stack_top@l
        mfmsr   3
        ori     3, 3, MSR_FP
        oris    3, 3, 0x0200            /* AltiVec, if the CPU has it */
        rlwinm  3, 3, 0, 26, 24         /* the exceptions at 0 */
        mtmsr   3
        isync
        bl      test_main
        b       .

        .section .reset, "ax"
#ifdef RCG_POWERMAC_G5
        li      3, 0
        .long   0x7c600164              /* mtmsrd 3: to 32-bit mode */
        isync
#endif
        lis     3, start@ha
        addi    3, 3, start@l
        mtctr   3
        bctr
#endif

        .bss
        .balign 16
        .space  0x10000
stack_top:
        .space  64
#ifdef __powerpc64__
        .globl  out4
        .balign 8
out4:   .space  8
#endif
