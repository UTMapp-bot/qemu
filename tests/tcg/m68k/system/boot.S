/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Start and exceptions for the tests of RCG's gadgets on the virt machine with
 * an m68040. The code of a test runs in user or supervisor mode and ends with
 * TRAP #0.
 */
#include "rcg-low.h"

        .section .text.boot, "ax"
        .global _start
_start:
        move.w  #0x2700, %sr
        lea     __stack, %sp
        lea     vectors, %a0
        move.w  #255, %d0
0:      move.l  #exception, (%a0)+
        dbra    %d0, 0b
        lea     vectors, %a0
        movec   %a0, %vbr
        /* What is not of the test itself is mapped as it is. */
        move.l  #0x0000c000, %d0
        movec   %d0, %itt0
        /* Of that, a test can only run its code. */
        move.l  #0x0000a000, %d0
        movec   %d0, %dtt0
        move.l  #0xff00a040, %d0
        movec   %d0, %dtt1
        jsr     test_main
        moveq   #0, %d0
        move.l  %d0, -(%sp)
        jsr     rcg_exit

/*
 * Runs what rcg_in says until an exception, and puts the state then, and the
 * rest of its stack frame, in rcg_out. %sp there is where that frame is, if it
 * was in supervisor mode.
 */
        .text
        .global rcg_run
rcg_run:
        movem.l %d2-%d7/%a2-%a6, -(%sp)
        move.l  %sp, saved_sp
        movea.l rcg_in + RCG_SP, %a0
        move.l  %a0, %usp
        btst    #5, rcg_in + RCG_SR + 2
        beq     1f
        /* In supervisor mode the test has the stack of the exceptions. */
        movea.l %a0, %sp
1:      clr.w   -(%sp)
        move.l  rcg_in + RCG_PC, -(%sp)
        move.w  rcg_in + RCG_SR + 2, -(%sp)
        movem.l rcg_in, %d0-%d7/%a0-%a6
        rte

exception:
        movem.l %d0-%d7/%a0-%a6, rcg_out
        lea     rcg_out, %a1
        moveq   #0, %d0
        move.w  (%sp), %d0
        movea.l %sp, %a0
        btst    #13, %d0
        bne     1f
        move.l  %usp, %a0
1:      move.l  %a0, RCG_SP(%a1)
        move.l  %d0, RCG_SR(%a1)
        move.l  2(%sp), RCG_PC(%a1)
        move.w  6(%sp), %d0
        andi.w  #0xfff, %d0
        move.l  %d0, RCG_VECTOR(%a1)
        clr.l   RCG_FAULT(%a1)
        clr.l   RCG_SSW(%a1)
        cmpi.w  #RCG_VECTOR_TRACE, %d0
        beq     0f
        cmpi.w  #8, %d0
        bne     1f
        move.l  0x14(%sp), RCG_FAULT(%a1)
        move.w  0xc(%sp), RCG_SSW + 2(%a1)
        /* The test can go on after a fault or a traced instruction. */
0:      tst.l   rcg_fixup
        beq     1f
        movea.l rcg_fixup, %a0
        jsr     (%a0)
        tst.b   %d0
        beq     1f
        movem.l rcg_out, %d0-%d7/%a0-%a6
        rte
1:      movea.l saved_sp, %sp
        movem.l (%sp)+, %d2-%d7/%a2-%a6
        rts

        .bss
        .balign 1024
vectors:
        .space  1024
saved_sp:
        .space  4
