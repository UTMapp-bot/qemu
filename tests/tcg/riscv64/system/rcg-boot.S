/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The start of RCG's tests, which is to be linked first: sets up a stack and
 * the exceptions, calls main(), and exits QEMU with what that returns.
 */

    .text
    .global _start
_start:
    /* A second CPU only makes QEMU keep accesses atomic. */
    csrr    t0, mhartid
    beqz    t0, 2f
1:  wfi
    j       1b
2:
    la      sp, rcg_stack + 65536
    la      t0, rcg_exception
    csrw    mtvec, t0
    call    rcg_init
    call    main

    /* SYS_EXIT_EXTENDED with ADP_Stopped_ApplicationExit */
    addi    sp, sp, -16
    li      t0, 0x20026
    sd      t0, 0(sp)
    sd      a0, 8(sp)
    li      a0, 0x20
    mv      a1, sp
    .option norvc
    .balign 16
    slli    zero, zero, 0x1f
    ebreak
    srai    zero, zero, 0x7
    j       .
