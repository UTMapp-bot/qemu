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
.section .bss
.balign 16
l2_save: .skip 8
.globl l2_esr
l2_esr: .skip 8
.globl l2_irq
l2_irq: .skip 8
