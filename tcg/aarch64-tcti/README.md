# QEMU Tiny-Code Threaded Interpreter (AArch64)

A TCG backend that chains together JOP/ROP-ish gadgets to massively reduce interpreter overhead vs TCI.
Platform-dependent; but usable when JIT isn't available; e.g. on platforms that lack WX mappings. The general idea squish the addresses of a gadget sequence into a "queue" and then write each gadget so it ends in a "dequeue-jump".

Execution occurs by jumping into the first gadget, and letting it just play back some linear-overhead native code sequences for a while.

Since TCG-TCI is optimized for sets of 16 GP registers and aarch64 has 30, we could easily keep JIT/QEMU and guest state separate, and since 16\*16 is reasonably small we could actually have a set of reasonable gadgets for each combination of operands.


## Register Convention

| Regs    | Use                   |
| :------ | :-------------------- |
| x0-x7   | TCG R0-R7 (call args) |
| x13     | TCG R13               |
| x14     | TCG R14 (env)         |
| x15     | TCG R15 (call stack)  |
| x19-x23 | TCG R8-R12, preserved across calls |
| x24     | TCTI temporary        |
| x25     | saved IP during call  |
| x26     | TCTI temporary        |
| x27     | TCTI temporary        |
| x28     | Thread-stream pointer |
| x30     | Link register         |
| v16-v23 | Guest Vector Registers |
| NZCV    | carry, comparisons    |
| SP      | Stack Pointer, host   |
| PC      | Program Counter, host |

In pseudocode:

| Symbol | Meaning                             |
| :----- | :---------------------------------- |
| Rd     | stand-in for destination register   |
| Rn     | stand-in for first source register  |
| Rm     | stand-in for second source register |

## Gadget Structure

### End of gadget

Each gadget ends by advancing our bytecode pointer, and then executing from thew new location.

```asm
# Load our next gadget address from our bytecode stream, advancing it, and jump to the next gadget.

ldr x27, [x28], #8\n
br x27
```

## Calling into QEMU's C codebase

When calling into C, we lose control over which registers are used. TCG knows that a call clobbers
x0-x7, x13 and v16-v23 (R8-R12 are in x19-x23, which a callee preserves), so we only have to save the registers with a fixed purpose:

```asm
stp x14, x15, [sp, #-16]!
stp x28, lr,  [sp, #-16]!
```

Upon returning to the gadget stream, we'll then restore them.

```asm
ldp x28, lr,  [sp], #16
ldp x14, x15, [sp], #16
```

TCG passes helper arguments in x0-x7, as the ABI does. There is no support for arguments on the stack.

## 32-bit values

The upper half of a register that holds a 32-bit value is undefined. Gadgets either operate on `W`
registers, or produce a result whose lower half does not depend on the upper half of their inputs.

## Carry and comparisons

A gadget only changes NZCV if that is its output, so flags survive from one gadget to the next.

- `addco`, `addcio`, `subbo` and `subbio` leave their carry there for `addci`, `addcio`, `subbi` and
  `subbio`. As usual on AArch64, the flag is the inverse of a borrow.
- `negsetcond` and `movcond` are a `cmp` gadget, followed by one that uses the flags.

## Guest memory accesses

`qemu_ld` and `qemu_st` have a gadget for each `Rd` and `Rn`, for 32-bit and 64-bit guest addresses.
It looks the address up in the TLB, and calls the C helper on a miss. The _aligned_ variant also takes
a misaligned address as a miss. The gadget is followed by the MemOpIdx in the bytecode stream.

The fast paths have the offset of the TLB from env built in, so there is one set for each of the
lowest eight MMU indexes. Everything else has only the call to the helper, as do accesses that need an
alignment larger than their size. The offset and the layout of the TLB are operands of the gadget's
`asm`, so the compiler fills them in.

For a guest with total store order there are _ordered_ variants, which use `LDAPR` and `STLR` instead
of a barrier before every access. They need FEAT_LRCPC and FEAT_LSE2, which is checked when QEMU
starts, and `-accel tcg,tcti-ordered=off` turns them off.

The templates for all of these are in `tcti_memory.py`. The gadgets that `target/i386/tcg/rcg-gen.py`
makes for whole x86-64 instructions use them too.

There are no byte-swapping accesses, as `tcg_target_has_memory_bswap()` tells TCG to swap in a
register instead.

## TCG Operations

Each operation needs an implementation for every platform; and probably a set of gadgets for each possible set of operands.

At 16 registers, that means that

1 operand =\> 16 gadgets\
2 operands =\> 256 gadgets\
3 operands =\> 2744 gadgets

as those with three operands, and guest memory accesses, leave out R14 and R15, which TCG does not
allocate.

### call

Calls a helper function by address.

**IR Format**: `br <ptr address>`\
**Gadget type:** single

```asm
    # Get our C runtime function's location as a pointer-sized immediate...
    "ldr x27, [x28], #8",

    # Store our TB return address for our helper. This is necessary so the GETPC()
    # macro works correctly as used in helper functions.
    "str x28, [x25]",

    # Prepare ourselves to call into our C runtime...
    *C_CALL_PROLOGUE,

    # ... perform the call itself ...
    "blr x27",

    # Save the result of our call for later.
    "mov x27, x0",

    # ... and restore our environment.
    *C_CALL_EPILOGUE,

    # Restore our return value.
    "mov x0, x27"
```

### br

Branches to a given immediate address. Branches are

**IR Format**: `br <ptr address>`\
**Gadget type:** single

```asm
# Use our immediate argument as our new bytecode-pointer location.
ldr x28, [x28]
```

### setcond_i32

Performs a comparison between two 32-bit operands.

**IR Format**: `setcond32 <cond>, Rd, Rn, Rm`\
**Gadget type:** treated as 10 operations with variants for every `Rd`/`Rn`/`Rm` (40,960)

```asm
subs Wd, Wn, Wm
cset Wd, <cond>
```

| QEMU Cond | AArch64 Cond |
| :-------- | :----------- |
| EQ        | EQ           |
| NE        | NE           |
| LT        | LT           |
| GE        | GE           |
| LE        | LE           |
| GT        | GT           |
| LTU       | LO           |
| GEU       | HS           |
| LEU       | LS           |
| GTU       | HI           |

### setcond_i64

Performs a comparison between two 32-bit operands.

**IR Format**: `setcond64 <cond>, Rd, Rn, Rm`\
**Gadget type:** treated as 10 operations with variants for every `Rd`/`Rn`/`Rm` (40,960)

```asm
subs Xd, Xn, Xm
cset Xd, <cond>
```

Comparison chart is the same as the `_i32` variant.

### brcond_i32

Compares two 32-bit numbers, and branches if the comparison is true.

**IR Format**: `brcond Rn, Rm, <cond>`\
**Gadget type:** treated as 10 operations with variants for every `Rn`/`Rm` (2560)

```asm
# Perform our comparison and conditional branch.
subs Wrz, Wn, Wm
br<cond> taken

    # Consume the branch target, without using it.
    add x28, x28, #8

    # Perform our end-of-instruction epilogue.
    <epilogue here>

taken:

    # Update our bytecode pointer to take the label.
    ldr x28, [x28]
```

Comparison chart is the same as in `setcond_i32` .

### brcond_i64

Compares two 64-bit numbers, and branches if the comparison is true.

**IR Format**: `brcond Rn, Rm, <cond>`\
**Gadget type:** treated as 10 operations with variants for every `Rn`/`Rm` (2560)

```asm
# Perform our comparison and conditional branch.
subs Xrz, Xn, Xm
br<cond> taken

    # Consume the branch target, without using it.
    add x28, x28, #8

    # Perform our end-of-instruction epilogue.
    <epilogue here>

taken:

    # Update our bytecode pointer to take the label.
    ldr x28, [x28]
```

Comparison chart is the same as in `setcond_i32` .

### mov_i32

Moves a value from a register to another register.

**IR Format**: `mov Rd, Rn`\
**Gadget type:** gadget per `Rd` + `Rn` combo (256)

```asm
mov Rd, Rn
```

### mov_i64

Moves a value from a register to another register.

**IR Format**: `mov Rd, Rn`\
**Gadget type:** gadget per `Rd` + `Rn` combo (256)

```asm
mov Xd, Xn
```

### tci_movi_i32

Moves an 32b immediate into a register.

**IR Format**: `mov Rd, #imm32`\
**Gadget type:** gadget per `Rd` (16)

```asm
ldr w27, [x28], #4
mov Wd, w27
```

### tci_movi_i64

Moves an 64b immediate into a register.

**IR Format**: `mov Rd, #imm64`\
**Gadget type:** gadget per `Rd` (16)

```asm
ldr x27, [x28], #4
mov Xd, x27
```

### ld8u_i32 / ld8u_i64

Load byte from host memory to register.

**IR Format**: `ldr Rd, Rn, <signed offset>`\
**Gadget type:** gadget per `Rd` & `Rn` (256)

```asm
ldrsw x27, [x28], #4
ldrb Xd, [Xn, x27]
```

### ld8s_i32 / ld8s_i64

Load byte from host memory to register; sign extending.

**IR Format**: `ldr Rd, Rn, <signed offset>`\
**Gadget type:** gadget per `Rd` & `Rn` (256)

```asm
ldrsw x27, [x28], #4
ldrsb Xd, [Xn, x27]
```

### ld16u_i32 / ld16u_i64

Load 16b from host memory to register.

**IR Format**: `ldr Rd, Rn, <signed offset>`\
**Gadget type:** gadget per `Rd` & `Rn` (256)

```asm
ldrsw x27, [x28], #4
ldrh Wd, [Xn, x27]
```

### ld16s_i32 / ld16s_i64

Load 16b from host memory to register; sign extending.

**IR Format**: `ldr Rd, Rn, <signed offset>`\
**Gadget type:** gadget per `Rd` & `Rn` (256)

```asm
ldrsw x27, [x28], #4
ldrsh Xd, [Xn, x27]
```

### ld32u_i32 / ld32u_i64

Load 32b from host memory to register.

**IR Format**: `ldr Rd, Rn, <signed offset>`\
**Gadget type:** gadget per `Rd` & `Rn` (256)

```asm
ldrsw x27, [x28], #4
ldr Wd, [Xn, x27]
```

### ld32s_i64

Load 32b from host memory to register; sign extending.

**IR Format**: `ldr Rd, Rn, <signed offset>`\
**Gadget type:** gadget per `Rd` & `Rn` (256)

```asm
ldrsw x27, [x28], #4
ldrsw Xd, [Xn, x27]
```

### ld_i64

Load 64b from host memory to register.

**IR Format**: `ldr Rd, Rn, <signed offset>`\
**Gadget type:** gadget per `Rd` & `Rn` (256)

```asm
ldrsw x27, [x28], #4
ldr Xd, [Xn, x27]
```

### st8_i32 / st8_i64

Stores byte from register to host memory.

**IR Format**: `str Rd, Rn, <signed offset>`\
**Gadget type:** gadget per `Rd` & `Rn` (256)

```asm
ldrsw x27, [x28], #4
strb Wd, [Xn, x27]
```

### st16_i32 / st16_i64

Stores 16b from register to host memory.

**IR Format**: `str Rd, Rn, <signed offset>`\
**Gadget type:** gadget per `Rd` & `Rn` (256)

```asm
ldrsw x27, [x28], #4
strh Wd, [Xn, x27]
```

### st_i32 / st32_i64

Stores 32b from register to host memory.

**IR Format**: `str Rd, Rn, <signed offset>`\
**Gadget type:** gadget per `Rd` & `Rn` (256)

```asm
ldrsw x27, [x28], #4
str Wd, [Xn, x27]
```

### st_i64

Stores 64b from register to host memory.

**IR Format**: `str Rd, Rn, <signed offset>`\
**Gadget type:** gadget per `Rd` & `Rn` (256)

```asm
ldrsw x27, [x28], #4
str Xd, [Xn, x27]
```

### qemu_ld

Loads from _guest_ memory to register. See above.

**IR Format**: `ld Rd, <foreign/guest pointer>, <memory operation>`  
**Gadget type:** gadget per `Rd`, `Rn` (196), size, alignment, address width and MMU index

### qemu_st

Stores from a register to _guest_ memory. See above.

**IR Format**: `st Rd, <foreign/guest pointer>, <memory operation>`  
**Gadget type:** gadget per `Rd`, `Rn` (196), size, alignment, address width and MMU index

### add_i32

Adds two 32-bit numbers.

**IR Format**: `add Rd, Rn, Rm`\
**Gadget type:** gadget per `Rd`, `Rn`, `Rm` (2744)

```asm
add Wd, Wn, Wm
```

### add_i64

Adds two 64-bit numbers.

**IR Format**: `add Rd, Rn, Rm`\
**Gadget type:** gadget per `Rd`, `Rn`, `Rm` (2744)

```asm
add Xd, Xn, Xm
```

### sub_i32

Subtracts two 32-bit numbers.

**IR Format**: `add Rd, Rn, Rm`\
**Gadget type:** gadget per `Rd`, `Rn`, `Rm` (2744)

```asm
Sub Wd, Wn, Wm
```

### sub_i64

Subtracts two 64-bit numbers.

**IR Format**: `sub Rd, Rn, Rm`\
**Gadget type:** gadget per `Rd`, `Rn`, `Rm` (2744)

```asm
sub Xd, Xn, Xm
```

### mul_i32

Multiplies two 32-bit numbers.

**IR Format**: `mul Rd, Rn, Rm`\
**Gadget type:** gadget per `Rd`, `Rn`, `Rm` (2744)

```asm
mul Wd, Wn, Wm
```

### mul_i64

Multiplies two 64-bit numbers.

**IR Format**: `mul Rd, Rn, Rm`\
**Gadget type:** gadget per `Rd`, `Rn`, `Rm` (2744)

```asm
mul Xd, Xn, Xm
```

### div_i32

Divides two 32-bit numbers; considering them signed.

**IR Format**: `div Rd, Rn, Rm`\
**Gadget type:** gadget per `Rd`, `Rn`, `Rm` (2744)

```asm
sdiv Wd, Wn, Wm
```

### div_i64

Divides two 64-bit numbers; considering them signed.

**IR Format**: `div Rd, Rn, Rm`\
**Gadget type:** gadget per `Rd`, `Rn`, `Rm` (2744)

```asm
sdiv Xd, Xn, Xm
```

### divu_i32

Divides two 32-bit numbers; considering them unsigned.

**IR Format**: `div Rd, Rn, Rm`\
**Gadget type:** gadget per `Rd`, `Rn`, `Rm` (2744)

```asm
udiv Wd, Wn, Wm
```

### divu_i64

Divides two 32-bit numbers; considering them unsigned.

**IR Format**: `div Rd, Rn, Rm`\
**Gadget type:** gadget per `Rd`, `Rn`, `Rm` (2744)

```asm
udiv Xd, Xn, Xm
```

### rem_i32

Computes the division remainder (modulus) of two 32-bit numbers; considering them signed.

**IR Format**: `rem Rd, Rn, Rm`\
**Gadget type:** gadget per `Rd`, `Rn`, `Rm` (2744)

```asm
sdiv    w27, Wn, Wm
msub    Wd, w27, Wm, Wn
```

### rem_i64

Computes the division remainder (modulus) of two 64-bit numbers; considering them signed.

**IR Format**: `rem Rd, Rn, Rm`\
**Gadget type:** gadget per `Rd`, `Rn`, `Rm` (2744)

```asm
sdiv    x27, Xn, Xm
msub    Xd, x27, Xm, Xn
```

### remu_i32

Computes the division remainder (modulus) of two 32-bit numbers; considering them unsigned.

**IR Format**: `rem Rd, Rn, Rm`\
**Gadget type:** gadget per `Rd`, `Rn`, `Rm` (2744)

```asm
udiv    w27, Wn, Wm
msub    Wd, w27, Wm, Wn
```

### remu_i64

Computes the division remainder (modulus) of two 32-bit numbers; considering them unsigned.

**IR Format**: `rem Rd, Rn, Rm`\
**Gadget type:** gadget per `Rd`, `Rn`, `Rm` (2744)

```asm
udiv    x27, Xn, Xm
msub    Xd, x27, Xm, Xn
```

### not_i32

Logically inverts a 32-bit number.

**IR Format**: `not Rd, Rn`\
**Gadget type:** gadget per `Rd`, `Rn` (256)

```asm
mvn Wd, Wn
```

### not_i64

Logically inverts a 64-bit number.

**IR Format**: `not Rd, Rn`\
**Gadget type:** gadget per `Rd`, `Rn` (256)

```asm
mvn Xd, Xn
```

### neg_i32

Arithmetically inverts (two's compliment) a 32-bit number.

**IR Format**: `not Rd, Rn`\
**Gadget type:** gadget per `Rd`, `Rn` (256)

```asm
neg Wd, Wn
```

### neg_i64

Arithmetically inverts (two's compliment) a 64-bit number.

**IR Format**: `not Rd, Rn`\
**Gadget type:** gadget per `Rd`, `Rn` (256)

```asm
neg Xd, Xn
```

### and_i32

Logically ANDs two 32-bit numbers.

**IR Format**: `and Rd, Rn, Rm`\
**Gadget type:** gadget per `Rd`, `Rn`, `Rm` (2744)

```asm
and Wd, Wn, Wm
```

### and_i64

Logically ANDs two 64-bit numbers.

**IR Format**: `and Rd, Rn, Rm`\
**Gadget type:** gadget per `Rd`, `Rn`, `Rm` (2744)

```asm
and Xd, Xn, Xm
```

### or_i32

Logically ORs two 32-bit numbers.

**IR Format**: `or Rd, Rn, Rm`\
**Gadget type:** gadget per `Rd`, `Rn`, `Rm` (2744)

```asm
or Wd, Wn, Wm
```

### or_i64

Logically ORs two 64-bit numbers.

**IR Format**: `or Rd, Rn, Rm`\
**Gadget type:** gadget per `Rd`, `Rn`, `Rm` (2744)

```asm
or Xd, Xn, Xm
```

### xor_i32

Logically XORs two 32-bit numbers.

**IR Format**: `xor Rd, Rn, Rm`\
**Gadget type:** gadget per `Rd`, `Rn`, `Rm` (2744)

```asm
eor Wd, Wn, Wm
```

### xor_i64

Logically XORs two 64-bit numbers.

**IR Format**: `xor Rd, Rn, Rm`\
**Gadget type:** gadget per `Rd`, `Rn`, `Rm` (2744)

```asm
eor Xd, Xn, Xm
```

### shl_i32

Logically shifts a 32-bit number left.

**IR Format**: `shl Rd, Rn, Rm`\
**Gadget type:** gadget per `Rd`, `Rn`, `Rm` (2744)

```asm
lsl Wd, Wn, Wm
```

### shl_i64

Logically shifts a 64-bit number left.

**IR Format**: `shl Rd, Rn, Rm`\
**Gadget type:** gadget per `Rd`, `Rn`, `Rm` (2744)

```asm
lsl Xd, Xn, Xm
```

### shr_i32

Logically shifts a 32-bit number right.

**IR Format**: `shr Rd, Rn, Rm`\
**Gadget type:** gadget per `Rd`, `Rn`, `Rm` (2744)

```asm
lsr Wd, Wn, Wm
```

### shr_i64

Logically shifts a 64-bit number right.

**IR Format**: `shr Rd, Rn, Rm`\
**Gadget type:** gadget per `Rd`, `Rn`, `Rm` (2744)

```asm
lsr Xd, Xn, Xm
```

### sar_i32

Arithmetically shifts a 32-bit number right.

**IR Format**: `sar Rd, Rn, Rm`\
**Gadget type:** gadget per `Rd`, `Rn`, `Rm` (2744)

```asm
asr Wd, Wn, Wm
```

### sar_i64

Arithmetically shifts a 64-bit number right.

**IR Format**: `sar Rd, Rn, Rm`\
**Gadget type:** gadget per `Rd`, `Rn`, `Rm` (2744)

```asm
asr Xd, Xn, Xm
```

### rotl_i32

Rotates a 32-bit number left.

**IR Format**: `rotl Rd, Rn, Rm`\
**Gadget type:** gadget per `Rd`, `Rn`, `Rm` (2744)

```asm
rol Wd, Wn, Wm
```

### rotl_i64

Rotates a 64-bit number left.

**IR Format**: `rotl Rd, Rn, Rm`\
**Gadget type:** gadget per `Rd`, `Rn`, `Rm` (2744)

```asm
rol Xd, Xn, Xm
```

### rotr_i32

Rotates a 32-bit number right.

**IR Format**: `rotr Rd, Rn, Rm`\
**Gadget type:** gadget per `Rd`, `Rn`, `Rm` (2744)

```asm
ror Wd, Wn, Wm
```

### rotr_i64

Rotates a 64-bit number right.

**IR Format**: `rotr Rd, Rn, Rm`\
**Gadget type:** gadget per `Rd`, `Rn`, `Rm` (2744)

```asm
ror Xd, Xn, Xm
```

### deposit

Replaces a bitfield of `Rd`.

**IR Format**: `deposit Rd, Rd, Rn, <offset>, <length>`  
**Gadget type:** gadget per `Rd`, `Rn` (256); the mask and the shift count are immediates

```asm
ldp     x26, x27, [x28], #16
lsl     x27, Xn, x27
and     x27, x27, x26
bic     Xd, Xd, x26
orr     Xd, Xd, x27
```

### extract / sextract

Extracts a bitfield. A field of 8, 16 or 32 bits at offset 0 uses the `ext` gadgets instead.

**IR Format**: `extract Rd, Rn, <offset>, <length>`  
**Gadget type:** gadget per `Rd`, `Rn` (256); both shift counts are immediates

```asm
ldp     x26, x27, [x28], #16
lsl     Xd, Xn, x26
lsr     Xd, Xd, x27
```

### ext8s_i32

Sign extends the lower 8b of a register into a 32b destination.

**IR Format**: `ext8s Rd, Rn`\
**Gadget type:** gadget per `Rd`, `Rn` (256)

```asm
sxtb Wd, Wn
```

### ext8s_i64

Sign extends the lower 8b of a register into a 64b destination.

**IR Format**: `ext8s Rd, Rn`\
**Gadget type:** gadget per `Rd`, `Rn` (256)

```asm
sxtb Xd, Wn
```

### ext8u_i32

Zero extends the lower 8b of a register into a 32b destination.

**IR Format**: `ext8u Rd, Rn`\
**Gadget type:** gadget per `Rd`, `Rn` (256)

```asm
and Xd, Xn, #0xff
```

### ext8u_i64

Zero extends the lower 8b of a register into a 64b destination.

**IR Format**: `ext8u Rd, Rn`\
**Gadget type:** gadget per `Rd`, `Rn` (256)

```asm
and Xd, Xn, #0xff
```

### ext16s_i32

Sign extends the lower 16b of a register into a 32b destination.

**IR Format**: `ext16s Rd, Rn`\
**Gadget type:** gadget per `Rd`, `Rn` (256)

```asm
sxth Xd, Wn
```

### ext16s_i64

Sign extends the lower 16b of a register into a 64b destination.

**IR Format**: `ext16s Rd, Rn`\
**Gadget type:** gadget per `Rd`, `Rn` (256)

```asm
sxth Xd, Wn
```

### ext16u_i32

Zero extends the lower 16b of a register into a 32b destination.

**IR Format**: `ext16u Rd, Rn`\
**Gadget type:** gadget per `Rd`, `Rn` (256)

```asm
and Wd, Wn, #0xffff
```

### ext16u_i64

Zero extends the lower 16b of a register into a 32b destination.

**IR Format**: `ext16u Rd, Rn`\
**Gadget type:** gadget per `Rd`, `Rn` (256)

```asm
and Wd, Wn, #0xffff
```

### ext32s_i64

Sign extends the lower 32b of a register into a 64b destination.

**IR Format**: `ext32s Rd, Rn`\
**Gadget type:** gadget per `Rd`, `Rn` (256)

```asm
sxtw Xd, Wn
```

### ext32u_i64

Zero extends the lower 32b of a register into a 64b destination.

**IR Format**: `ext32s Rd, Rn`\
**Gadget type:** gadget per `Rd`, `Rn` (256)

```asm
sxtw Xd, Wn
```

### ext_i32_i64

Sign extends the lower 32b of a register into a 64b destination.

**IR Format**: `ext32s Rd, Rn`\
**Gadget type:** gadget per `Rd`, `Rn` (256)

```asm
sxtw Xd, Wn
```

### extu_i32_i64

Zero extends the lower 32b of a register into a 32b destination.

**IR Format**: `ext32u Rd, Rn`\
**Gadget type:** gadget per `Rd`, `Rn` (256)

```asm
and Xd, Xn, #0xffffffff
```

### bswap16_i32

Byte-swaps a 16b quantity.

**IR Format**: `bswap16 Rd, Rn`\
**Gadget type:** gadget per `Rd`, `Rn` (256)

```asm
rev     w27, Wn
lsr     Wd, w27, #16
```

### bswap16_i64

Byte-swaps a 16b quantity.

**IR Format**: `bswap16 Rd, Rn`\
**Gadget type:** gadget per `Rd`, `Rn` (256)

```asm
rev     w27, Wn
lsr     Wd, w27, #16
```

### bswap32_i32

Byte-swaps a 32b quantity.

**IR Format**: `bswap32 Rd, Rn`\
**Gadget type:** gadget per `Rd`, `Rn` (256)

```asm
rev     Wd, Wn
```

### bswap32_i64

Byte-swaps a 32b quantity.

**IR Format**: `bswap32 Rd, Rn`\
**Gadget type:** gadget per `Rd`, `Rn` (256)

```asm
rev     Wd, Wn
```

### bswap64_i64

Byte-swaps a 64b quantity.

**IR Format**: `bswap64 Rd, Rn`\
**Gadget type:** gadget per `Rd`, `Rn` (256)

```asm
rev     Xd, Xn
```

### exit_tb

Exits the translation block, with an immediate as the return value.

**IR Format**: `exit_tb <return value>`  
**Gadget type:** single

```asm
ldr     x0, [x28], #8
ret
```

### goto_ptr

Continues with the bytecode that `Rd` points to. If there is no next translation block,
that's the "epilogue": an `exit_tb` with a return value of 0.

**IR Format**: `goto_ptr Rd`  
**Gadget type:** gadget per `Rd` (16)

```asm
mov     x28, Xd
```

### mb

Memory barrier.

**IR Format**: `mb <type>`  
**Gadget type:** gadget per type: `dmb ish`, `dmb ishst` or `dmb ishld`
