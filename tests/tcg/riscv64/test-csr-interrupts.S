/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * An interrupt that has been pending while it was masked must be taken right
 * after the instruction that unmasks it, whichever that is, and not after one
 * that masks it.
 */

#define MSTATUS_SIE   (1 << 1)
#define MSTATUS_MIE   (1 << 3)
#define MSTATUS_SPIE  (1 << 5)
#define MSTATUS_MPIE  (1 << 7)
#define MSTATUS_SPP   (1 << 8)
#define MSTATUS_MPP_S (1 << 11)
#define MSTATUS_MPP   (3 << 11)
#define IP_SSIP       (1 << 1)
#define IP_MSIP       (1 << 3)
#define CLINT_MSIP    0x2000000

/* Runs enough TBs for the main loop to have seen that it cannot be taken. */
.macro wait_masked
    li      t1, 1000
99: addi    t1, t1, -1
    bnez    t1, 99b
.endm

/*
 * The unmasking instruction comes after this, then the label at which the
 * interrupt is to be taken, with a JR S2 that must not be reached: but once
 * before, so that it is a TB that can be found without the main loop.
 */
.macro expect at, next
    addi    a0, a0, 1           /* which one failed, for the exit code */
    lla     s0, \at
    lla     s1, \next
    lla     s2, 98f
    jr      s0
98: lla     s2, fail
    wait_masked
.endm

    .option norvc
    .text
    .global _start
_start:
    li      a0, 0
    li      t0, -1
    csrw    pmpaddr0, t0
    li      t0, 0x1f
    csrw    pmpcfg0, t0
    lla     t0, m_trap
    csrw    mtvec, t0
    lla     t0, s_trap
    csrw    stvec, t0

    /* A software interrupt for M-mode */
    li      t0, CLINT_MSIP
    li      t1, 1
    sw      t1, 0(t0)
    li      t0, IP_MSIP
    csrw    mie, t0

    expect  1f, 2f
    csrsi   mstatus, MSTATUS_MIE
1:  jr      s2
2:  expect  1f, 2f
    li      t0, MSTATUS_MIE
    csrs    mstatus, t0
1:  jr      s2
2:  expect  1f, 2f
    li      t0, MSTATUS_MIE
    csrrs   t2, mstatus, t0
1:  jr      s2
2:  expect  1f, 2f
    csrr    t0, mstatus
    ori     t0, t0, MSTATUS_MIE
    csrw    mstatus, t0
1:  jr      s2
2:  expect  1f, 2f
    li      t0, MSTATUS_MPP | MSTATUS_MPIE
    csrs    mstatus, t0
    csrw    mepc, s0
    mret
1:  jr      s2
2:  /* An SRET to a mode in which M-mode's interrupts are always on */
    expect  1f, 2f
    li      t0, MSTATUS_SPP
    csrs    mstatus, t0
    csrw    sepc, s0
    sret
1:  jr      s2

2:  /* The same for S-mode */
    li      t0, CLINT_MSIP
    sw      zero, 0(t0)
    li      t0, IP_SSIP
    csrw    mideleg, t0
    csrw    mie, t0
    csrw    mip, t0
    li      t0, MSTATUS_MPP | MSTATUS_SIE
    csrc    mstatus, t0
    li      t0, MSTATUS_MPP_S
    csrs    mstatus, t0
    lla     t0, 1f
    csrw    mepc, t0
    mret

1:  expect  1f, 2f
    csrsi   sstatus, MSTATUS_SIE
1:  jr      s2
2:  expect  1f, 2f
    li      t0, MSTATUS_SIE
    csrs    sstatus, t0
1:  jr      s2
2:  expect  1f, 2f
    li      t0, MSTATUS_SPP | MSTATUS_SPIE
    csrs    sstatus, t0
    csrw    sepc, s0
    sret
1:  jr      s2
2:  /* Off and on again, with the interrupt that comes only then */
    expect  1f, 2f
    csrw    sie, zero
    csrsi   sstatus, MSTATUS_SIE
    csrrci  t2, sstatus, MSTATUS_SIE
    csrwi   sie, IP_SSIP
    csrr    t0, sscratch
    csrw    sscratch, t0
    csrs    sstatus, t2
1:  jr      s2
2:  li      a0, 0

fail:
    lla     a1, semiargs
    li      t0, 0x20026         /* ADP_Stopped_ApplicationExit */
    sd      t0, 0(a1)
    sd      a0, 8(a1)
    li      a0, 0x20            /* TARGET_SYS_EXIT_EXTENDED */
    .balign 16
    slli    zero, zero, 0x1f
    ebreak
    srai    zero, zero, 0x7
    j       .

/* These go on without a return, so that the interrupt is masked. */
    .balign 4
m_trap:
    csrr    t0, mcause
    li      t1, 1 << 63 | 3
    bne     t0, t1, fail
    csrr    t0, mepc
    bne     t0, s0, fail
    jr      s1

    .balign 4
s_trap:
    csrr    t0, scause
    li      t1, 1 << 63 | 1
    bne     t0, t1, fail
    csrr    t0, sepc
    bne     t0, s0, fail
    jr      s1

    .data
    .balign 8
semiargs:
    .space  16
