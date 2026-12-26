/*
 * hvdbt: code that blocks call
 *
 * Copyright (c) 2026 nfzerox
 *
 * SPDX-License-Identifier: MIT
 *
 * At fixed distances from OFF_STUBS: HELPER_* and STUB_* in translate.h.
 * Everything is called with BL, so that x30 tells where in the block.
 */
#include "../abi.h"

#define FRAME_SIZE  208

    .macro HELPER function
    add     sp, sp, #(WINDOW_SCRATCH + 0x1000)
    sub     sp, sp, #FRAME_SIZE
    stp     x16, x17, [sp, #128]
    adrp    x16, \function@PAGE
    add     x16, x16, \function@PAGEOFF
    b       Lcall_helper
    .p2align 5
    .endm

    .section __TEXT,__text,regular,pure_instructions
    .globl _stubs
    .p2align 12
_stubs:
    HELPER  _helper_shift
    HELPER  _helper_double_shift
    HELPER  _helper_div
    HELPER  _helper_string_compare
    HELPER  _helper_x87

    .org _stubs + 0x100
/* Adds the arithmetic flags and DF to x16.  Keeps NZCV. */
    mrs     x17, nzcv
    ubfx    x20, x17, #29, #1
    eor     x20, x20, #1
    orr     x16, x16, x20
    ubfx    x20, x17, #30, #1
    orr     x16, x16, x20, lsl #6
    ubfx    x20, x17, #31, #1
    orr     x16, x16, x20, lsl #7
    ubfx    x20, x17, #28, #1
    orr     x16, x16, x20, lsl #11
    eor     w20, w21, w21, lsr #4
    and     w20, w20, #0xf
    mov     w17, #0x9669
    lsr     w17, w17, w20
    and     w17, w17, #1
    orr     x16, x16, x17, lsl #2
    eor     x20, x25, x21
    and     x20, x20, #0x10
    orr     x16, x16, x20
    ldr     x20, [sp, #WINDOW_CPU]          /* CpuPage.df */
    ubfx    x20, x20, #63, #1
    orr     x16, x16, x20, lsl #10
    ret

    .org _stubs + 0x180
/* SAHF with AH in x16.  OF stays. */
    mrs     x17, nzcv
    and     x17, x17, #(1 << 28)
    ubfx    x20, x16, #7, #1
    orr     x17, x17, x20, lsl #31
    ubfx    x20, x16, #6, #1
    orr     x17, x17, x20, lsl #30
    ubfx    x20, x16, #0, #1
    eor     x20, x20, #1
    orr     x17, x17, x20, lsl #29
    msr     nzcv, x17
    ubfx    x20, x16, #2, #1
    eor     x21, x20, #1
    and     x20, x16, #0x10
    eor     x25, x21, x20
    ret

#if LOOKUP_WAYS != 4
#error "LOOKUP tries four entries"
#endif
/* The other LOOKUP_WAYS.  LOOKUP_COMPAT is part of the address if @compat. */
    .macro LOOKUP compat
    .irp    change, 16, 48, 16
    eor     x17, x17, #\change
    ldp     x20, x22, [x17]
    eor     x20, x20, x16
    .if \compat
    eor     x20, x20, #(1 << 63)
    .endif
    cbz     x20, 1f
    .endr
    svc     #SVC_MISS
1:  and     x18, x16, #~0xfff
    br      x22
    .endm

    .org _stubs + 0x1c0
/*
 * A block branches here, not with BL, when the first entry of the lookup table,
 * to which x17 points, was not the one for the address in x16.
 */
    LOOKUP  0
    .org _stubs + 0x220
    LOOKUP  1

    .p2align 6
Lcall_helper:
    stp     x0, x1, [sp]
    stp     x2, x3, [sp, #16]
    stp     x4, x5, [sp, #32]
    stp     x6, x7, [sp, #48]
    stp     x8, x9, [sp, #64]
    stp     x10, x11, [sp, #80]
    stp     x12, x13, [sp, #96]
    stp     x14, x15, [sp, #112]
    stp     x22, x23, [sp, #144]
    stp     x24, x30, [sp, #160]
    stp     x21, x25, [sp, #176]
    mrs     x17, nzcv
    str     x17, [sp, #192]
    mov     x0, sp
    blr     x16
    ldr     x17, [sp, #192]
    msr     nzcv, x17
    ldp     x0, x1, [sp]
    ldp     x2, x3, [sp, #16]
    ldp     x4, x5, [sp, #32]
    ldp     x6, x7, [sp, #48]
    ldp     x8, x9, [sp, #64]
    ldp     x10, x11, [sp, #80]
    ldp     x12, x13, [sp, #96]
    ldp     x14, x15, [sp, #112]
    ldp     x16, x17, [sp, #128]
    ldp     x22, x23, [sp, #144]
    ldp     x24, x30, [sp, #160]
    ldp     x21, x25, [sp, #176]
    add     sp, sp, #FRAME_SIZE
    sub     sp, sp, #(WINDOW_SCRATCH + 0x1000)
    ret
