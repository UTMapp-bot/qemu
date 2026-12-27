.arch armv8.2-a+fp
.globl _start
_start:
    adrp x0, stack_top
    add x0, x0, :lo12:stack_top
    mov sp, x0
    adr x0, vectors
    mrs x1, CurrentEL
    cmp x1, #8
    b.ne 1f
    msr vbar_el2, x0
    b 2f
1:  msr vbar_el1, x0
2:  isb
    bl cmain
3:  wfi
    b 3b
.macro VEC n
    .balign 128
    sub sp, sp, #256
    stp x0, x1, [sp]
    mov x0, #\n
    b common
.endm
.balign 2048
vectors:
    VEC 0
    VEC 1
    VEC 2
    VEC 3
    VEC 4
    VEC 5
    VEC 6
    VEC 7
    VEC 8
    VEC 9
    VEC 10
    VEC 11
    VEC 12
    VEC 13
    VEC 14
    VEC 15
common:
    stp x2, x3, [sp, #16]
    stp x4, x5, [sp, #32]
    stp x6, x7, [sp, #48]
    stp x8, x9, [sp, #64]
    stp x10, x11, [sp, #80]
    stp x12, x13, [sp, #96]
    stp x14, x15, [sp, #112]
    stp x16, x17, [sp, #128]
    stp x18, x30, [sp, #144]
    mov x1, sp
    bl trap
    ldp x2, x3, [sp, #16]
    ldp x4, x5, [sp, #32]
    ldp x6, x7, [sp, #48]
    ldp x8, x9, [sp, #64]
    ldp x10, x11, [sp, #80]
    ldp x12, x13, [sp, #96]
    ldp x14, x15, [sp, #112]
    ldp x16, x17, [sp, #128]
    ldp x18, x30, [sp, #144]
    ldp x0, x1, [sp]
    add sp, sp, #256
    eret
.section .bss
.balign 16
.skip 65536
stack_top:
.text
/* uint64_t run_l2(fn, arg, spsr, sp): run fn(arg) at EL1 until it does hvc */
.globl run_l2
run_l2:
    stp x19, x20, [sp, #-96]!
    stp x21, x22, [sp, #16]
    stp x23, x24, [sp, #32]
    stp x25, x26, [sp, #48]
    stp x27, x28, [sp, #64]
    stp x29, x30, [sp, #80]
    adrp x9, l2_save
    mov x10, sp
    str x10, [x9, :lo12:l2_save]
    msr elr_el2, x0
    msr spsr_el2, x2
    msr sp_el1, x3
    mov x0, x1
    isb
    eret
/* back to the caller of run_l2 with the result in x0 */
.globl l2_return
l2_return:
    adrp x9, l2_save
    ldr x10, [x9, :lo12:l2_save]
    mov sp, x10
    ldp x21, x22, [sp, #16]
    ldp x23, x24, [sp, #32]
    ldp x25, x26, [sp, #48]
    ldp x27, x28, [sp, #64]
    ldp x29, x30, [sp, #80]
    ldp x19, x20, [sp], #96
    ret
/* vectors of the EL1 guest: count, and skip the instruction or take the interrupt */
.balign 2048
.globl l2_vectors
l2_vectors:
    .skip 0x200
    stp x0, x1, [sp, #-16]!
    mrs x0, esr_el1
    adrp x1, l2_esr
    str x0, [x1, :lo12:l2_esr]
    mrs x0, elr_el1
    add x0, x0, #4
    msr elr_el1, x0
    ldp x0, x1, [sp], #16
    eret
    .balign 128
    stp x0, x1, [sp, #-16]!
    mrs x0, S3_0_C12_C12_0      /* ICC_IAR1_EL1, virtual here */
    adrp x1, l2_irq
    str x0, [x1, :lo12:l2_irq]
    msr S3_0_C12_C12_1, x0
    isb
    ldp x0, x1, [sp], #16
    eret
.globl second
second:
    adrp x0, stack2 + 4096
    add x0, x0, :lo12:(stack2 + 4096)
    mov sp, x0
    adr x0, vectors
    msr vbar_el2, x0
    isb
    bl second_main
1:  b 1b
/*
 * uint64_t regs_kept(addr, val): store val to addr, which makes QEMU take memory
 * away from this guest, and return how many registers are not as before.
 */
.macro EACH insn
    .irp r, 2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30
    \insn \r
    .endr
.endm
.macro SETX r
    mov x\r, #0x5a00 + \r
    movk x\r, #0xc3\r, lsl #48
.endm
.macro CMPX r
    .if \r > 3
    mov x2, #0x5a00 + \r
    movk x2, #0xc3\r, lsl #48
    cmp x\r, x2
    cinc x0, x0, ne
    .endif
.endm
.globl regs_kept
regs_kept:
    stp x19, x20, [sp, #-112]!
    stp x21, x22, [sp, #16]
    stp x23, x24, [sp, #32]
    stp x25, x26, [sp, #48]
    stp x27, x28, [sp, #64]
    stp x29, x30, [sp, #80]
    msr tpidr_el0, x0
    mov x2, sp
    msr tpidr_el1, x2
    EACH SETX
    fmov d0, x4
    fmov d15, x5
    fmov d31, x6
    msr elr_el1, x7
    msr far_el1, x8
    msr contextidr_el1, x9
    mov x3, #0x60000000
    msr nzcv, x3
    str w1, [x0]
    mrs x2, nzcv
    cmp x2, x3
    cset x3, ne
    mrs x2, tpidr_el0
    cmp x2, x0
    mov x0, x3
    cinc x0, x0, ne
    mrs x2, tpidr_el1
    mov x3, sp
    cmp x2, x3
    cinc x0, x0, ne
    EACH CMPX
    fmov x2, d0
    cmp x2, x4
    cinc x0, x0, ne
    fmov x2, d15
    cmp x2, x5
    cinc x0, x0, ne
    fmov x2, d31
    cmp x2, x6
    cinc x0, x0, ne
    mrs x2, elr_el1
    cmp x2, x7
    cinc x0, x0, ne
    mrs x2, far_el1
    cmp x2, x8
    cinc x0, x0, ne
    mrs x2, contextidr_el1
    cmp w2, w9
    cinc x0, x0, ne
    ldp x21, x22, [sp, #16]
    ldp x23, x24, [sp, #32]
    ldp x25, x26, [sp, #48]
    ldp x27, x28, [sp, #64]
    ldp x29, x30, [sp, #80]
    ldp x19, x20, [sp], #112
    ret
.section .bss
.balign 16
l2_save: .skip 8
.globl l2_esr
l2_esr: .skip 8
.globl l2_irq
l2_irq: .skip 8
