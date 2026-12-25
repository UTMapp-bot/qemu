/*
 * hvdbt: exception vectors of the monitor
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * At EL0 SP_EL1 points to the MonitorCpu, which begins with the registers.
 * Nothing that EL0 has in a register is used as an address here.
 */
#include "../abi.h"

#define CPU_ELR     248         /* HvdbtCpu.elr */
#define CPU_ESR     264
/* The stack is the last part of the slot, behind three page tables. */
#define STACK_TOP   CPU_SLOT

    .macro VECTOR target
    .p2align 7
    b       \target
    .endm

    .macro ENTRY_FROM_EL0 function
    stp     x0, x1, [sp]
    stp     x2, x3, [sp, #16]
    stp     x4, x5, [sp, #32]
    stp     x6, x7, [sp, #48]
    stp     x8, x9, [sp, #64]
    stp     x10, x11, [sp, #80]
    stp     x12, x13, [sp, #96]
    stp     x14, x15, [sp, #112]
    stp     x16, x17, [sp, #128]
    stp     x18, x19, [sp, #144]
    stp     x20, x21, [sp, #160]
    stp     x22, x23, [sp, #176]
    stp     x24, x25, [sp, #192]
    stp     x26, x27, [sp, #208]
    stp     x28, x29, [sp, #224]
    str     x30, [sp, #240]
    mrs     x0, elr_el1
    mrs     x1, spsr_el1
    stp     x0, x1, [sp, #CPU_ELR]
    mrs     x0, esr_el1
    mrs     x1, far_el1
    stp     x0, x1, [sp, #CPU_ESR]
    mov     x18, sp
    add     x0, sp, #STACK_TOP
    mov     sp, x0
    mov     x29, xzr
    bl      \function
    b       _monitor_leave
    .endm

    .section __TEXT,__text,regular,pure_instructions
    .globl _monitor_vectors
    .p2align 11
_monitor_vectors:
    /* From EL1 */
    .rept 8
    VECTOR  Lunexpected
    .endr
    /* From EL0 */
    VECTOR  Lsync
    VECTOR  Lirq
    VECTOR  Lunexpected
    VECTOR  Lunexpected
    .rept 4
    VECTOR  Lunexpected
    .endr

/*
 * The host starts vCPUs here, at 0x800, with TPIDR_EL1 set to the MonitorCpu.
 */
    .globl _monitor_restart
    .p2align 7
_monitor_restart:
    mrs     x18, tpidr_el1
    add     x0, x18, #STACK_TOP
    mov     sp, x0
    mov     x29, xzr
    bl      _monitor_start
    b       _monitor_leave

    .p2align 6
Lsync:
    ENTRY_FROM_EL0 _monitor_sync
Lirq:
    ENTRY_FROM_EL0 _monitor_irq

/* There is no way back, so the registers do not matter. */
Lunexpected:
    mrs     x18, tpidr_el1
    add     x0, x18, #STACK_TOP
    mov     sp, x0
    bl      _monitor_unexpected

    .globl _monitor_leave
    .p2align 6
_monitor_leave:
    mov     sp, x18
    ldp     x0, x1, [sp, #CPU_ELR]
    msr     elr_el1, x0
    msr     spsr_el1, x1
    ldp     x0, x1, [sp]
    ldp     x2, x3, [sp, #16]
    ldp     x4, x5, [sp, #32]
    ldp     x6, x7, [sp, #48]
    ldp     x8, x9, [sp, #64]
    ldp     x10, x11, [sp, #80]
    ldp     x12, x13, [sp, #96]
    ldp     x14, x15, [sp, #112]
    ldp     x16, x17, [sp, #128]
    ldp     x18, x19, [sp, #144]
    ldp     x20, x21, [sp, #160]
    ldp     x22, x23, [sp, #176]
    ldp     x24, x25, [sp, #192]
    ldp     x26, x27, [sp, #208]
    ldp     x28, x29, [sp, #224]
    ldr     x30, [sp, #240]
    /*
     * ERET alone does not discard what an M3 has fetched before another
     * vCPU wrote the code.
     */
    isb
    eret

/* monitor_call(number) */
    .globl _monitor_call
_monitor_call:
    hvc     #0
    ret

    .globl _vectors_get
_vectors_get:
    stp     q0, q1, [x0]
    stp     q2, q3, [x0, #32]
    stp     q4, q5, [x0, #64]
    stp     q6, q7, [x0, #96]
    stp     q8, q9, [x0, #128]
    stp     q10, q11, [x0, #160]
    stp     q12, q13, [x0, #192]
    stp     q14, q15, [x0, #224]
    stp     q16, q17, [x0, #256]
    stp     q18, q19, [x0, #288]
    stp     q20, q21, [x0, #320]
    stp     q22, q23, [x0, #352]
    ret

    .globl _vectors_set
_vectors_set:
    ldp     q0, q1, [x0]
    ldp     q2, q3, [x0, #32]
    ldp     q4, q5, [x0, #64]
    ldp     q6, q7, [x0, #96]
    ldp     q8, q9, [x0, #128]
    ldp     q10, q11, [x0, #160]
    ldp     q12, q13, [x0, #192]
    ldp     q14, q15, [x0, #224]
    ldp     q16, q17, [x0, #256]
    ldp     q18, q19, [x0, #288]
    ldp     q20, q21, [x0, #320]
    ldp     q22, q23, [x0, #352]
    ret

    .globl _scratch_vectors_clear
_scratch_vectors_clear:
    movi    v24.2d, #0
    movi    v25.2d, #0
    movi    v26.2d, #0
    movi    v27.2d, #0
    movi    v28.2d, #0
    movi    v29.2d, #0
    movi    v30.2d, #0
    movi    v31.2d, #0
    ret
