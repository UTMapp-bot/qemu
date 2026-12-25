#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
""" RCG's gadget generator for PowerPC guests, 32-bit (ppc) and 64-bit (ppc64).

It writes the gadgets that translate/rcg.c.inc puts in place of the TCG ops of
an instruction. docs/devel/tcg-rcg.rst describes RCG.

A name here is the instruction's, and what a gadget has beyond it is in the
name's suffixes:

  _rc   the record form, which also sets CR0
  _o    the form with OE, which also sets OV and SO
  _d _x a load's or store's address is a register and a displacement, or two
        registers; _du and _xu also write it to the first
  _le   the access is little-endian, and _be that it is big-endian
  _n    the gadget is for a 64-bit CPU in 32-bit mode (MSR[SF] clear). Only
        those that differ then have one, right after the other in the table.
"""

import os
import re
import sys

SRC = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..")
sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(SRC, "tcg", "aarch64-tcti"))
import rcg  # noqa: E402
from rcg import A, ADDR, B, R, T, w  # noqa: E402

# State that has a global in translate.c and that gadgets reach at a fixed
# offset: the field of CPUPPCState. The translator learns from the table which
# of them a gadget reads and writes.
STATE = ("so", "ov", "ov32", "ca", "ca32", "ctr", "lr", "nip", "xer", "cfar",
         "access_type")
CRFS = tuple(f"crf{i}" for i in range(8))


class Gadget(rcg.Gadget):
    """ A gadget with what write() needs to know of it:

    body    a function that writes it with a Body
    narrow  whether it is the _n one
    access  the ACCESS_* that a fault of its reports """

    body = None
    narrow = False
    access = None

    def __init__(self, name, words, body, narrow=False, access=None, **kw):
        super().__init__(name + ("_n" if narrow else ""), words, **kw)
        self.body = body
        self.narrow = narrow
        self.access = access


class Body(rcg.Body):
    """ What the gadgets have in common. bits is the size of a register of
    the guest, target_ulong, and mode that of the mode the CPU is in. """

    bits = 32

    @property
    def mode(self):
        return 32 if self.spec.narrow else self.bits

    def reg(self, x, bits=None):
        """ The view of the host register x for bits, or a guest register. """
        return x if (bits or self.bits) == 64 else w(x)

    def get(self, dest, word):
        """ dest = the guest register, or part of env like "%[so]". """
        self.read_env(dest, word, self.bits)

    def put(self, value, word):
        self.write_env(value, word, self.bits)

    def get32(self, dest, word):
        """ dest = 32 bits, which a CR field has, or half a register. """
        self.read_env(dest, word, 32)

    def put32(self, value, word):
        self.write_env(value, word, 32)

    def alu(self, op, dest, *args):
        """ An instruction on guest registers. """
        self.emit(f"{op} " + ", ".join(self.reg(x) if x[0] == "x" else x
                                       for x in (dest, *args)))

    def cr_field(self, signed=True):
        """ T = the CR field for the host's flags after a comparison, with SO,
        clobbering R and B. """
        self.get32(B, "%[so]")
        self.emit(f"mov {w(T)}, #2",
                  f"csinc {w(T)}, {w(T)}, wzr, ne",
                  f"cset {w(R)}, {'lt' if signed else 'lo'}",
                  f"lsl {w(T)}, {w(T)}, {w(R)}",
                  f"orr {w(T)}, {w(B)}, {w(T)}, lsl #1")

    def record(self, value):
        """ Sets CR0 for value, as a record form does. """
        self.emit(f"cmp {self.reg(value, self.mode)}, #0")
        self.cr_field()
        self.put32(T, "%[crf0]")

    def set_ca(self, cond, ca32=None):
        """ CA = the condition. A 64-bit CPU has CA32, which is the same in
        32-bit mode, or else what the register ca32 has. It writes that one
        whether the CPU has it or not, as nothing reads it on those that do
        not. """
        self.emit(f"cset {w(T)}, {cond}")
        self.put(T, "%[ca]")
        if self.bits == 64:
            self.put(ca32 or T, "%[ca32]")

    def set_ov(self, ov, ov32=None):
        """ OV = the register ov, 0 or 1, and SO gathers it. Clobbers B. """
        self.get(B, "%[so]")
        self.put(ov, "%[ov]")
        if self.bits == 64:
            self.put(ov32 or ov, "%[ov32]")
        self.alu("orr", B, B, ov)
        self.put(B, "%[so]")

    def mask32(self, dest, value):
        """ dest = the low half of value, for a result that has 32 bits. """
        self.emit(f"mov {w(dest)}, {w(value)}")

    # Guest memory

    def _save_live(self, results=()):
        # What TCG's code stores before an access, for the MMUs that ask what
        # it was when it faults, only the slow path needs.
        save, restore = super()._save_live(results)
        return ([*save, f"mov w13, %[{self.spec.access.lower()}]",
                 f"str w13, [{self.env}, %[access_type]]"], restore)

    def address(self):
        """ ADDR = the address, which has 32 bits in 32-bit mode. """
        self.get(ADDR, "s1")
        if "disp" in self.spec.words:
            index = self.word("disp")
        else:
            self.get(T, "s2")
            index = T
        reg = self.reg(ADDR, self.mode)
        self.emit(f"add {reg}, {reg}, {self.reg(index, self.mode)}")

    def update(self):
        """ Writes the address back, if this is an update form. """
        if "a" in self.spec.words:
            self.put(ADDR, "a")


# Integer arithmetic and logic: what each instruction does to A, which has the
# first source, and B, the second, to make R.

def simple(op):
    return lambda g: g.alu(op, R, A, B)


def subf(g):
    g.alu("sub", R, B, A)


def inverted(op):
    def body(g):
        g.alu(op, R, A, B)
        g.alu("mvn", R, R)
    return body


def unary(op):
    return lambda g: g.alu(op, R, A)


def extend(op):
    return lambda g: g.emit(f"{op} {g.reg(R)}, {w(A)}")


def cntzw(g):
    g.emit(f"rbit {w(A)}, {w(A)}", f"clz {w(R)}, {w(A)}")


def cntzd(g):
    g.emit(f"rbit {A}, {A}", f"clz {R}, {A}")


def mullw(g):
    if g.bits == 64:
        g.emit(f"smull {R}, {w(A)}, {w(B)}")
    else:
        g.emit(f"mul {w(R)}, {w(A)}, {w(B)}")


def mulhw(op):
    return lambda g: g.emit(f"{op} {R}, {w(A)}, {w(B)}", f"lsr {R}, {R}, #32")


# A shift by a register takes its low six bits, so that a shift by 32 or more
# of a word in a double leaves the zeros, or signs, of the instruction.

def slw(g):
    g.emit(f"lsl {R}, {A}, {B}")
    g.mask32(R, R)


def srw(g):
    # A 32-bit load has cleared the upper half; a 64-bit one has not.
    if g.bits == 64:
        g.mask32(A, A)
    g.emit(f"lsr {R}, {A}, {B}")


def shift_double(op):
    def body(g):
        g.emit(f"{op} {R}, {A}, {B}", f"tst {B}, #0x40",
               f"csel {R}, xzr, {R}, ne")
    return body


def shifted_out(g, count):
    """ CA = whether A is negative and lost ones when it was shifted right by
    count, to R. """
    g.emit(f"lsl {T}, {R}, {count}", f"cmp {T}, {A}", f"cset {w(T)}, ne",
           f"and {T}, {T}, {A}, lsr #63")


def store_ca(g):
    g.put(T, "%[ca]")
    if g.bits == 64:
        g.put(T, "%[ca32]")


def sraw(g):
    g.emit(f"sxtw {A}, {w(A)}", f"asr {R}, {A}, {B}")
    shifted_out(g, B)
    store_ca(g)


def srawi(g):
    g.emit(f"sxtw {A}, {w(A)}", f"asr {R}, {A}, {g.word('imm')}")
    shifted_out(g, g.word("imm"))
    store_ca(g)


def srad(g):
    g.emit(f"asr {R}, {A}, {B}",
           f"lsl {T}, {R}, {B}", f"cmp {T}, {A}", f"cset {w(T)}, ne",
           f"tst {B}, #0x40", f"csinc {w(T)}, {w(T)}, wzr, eq",
           f"asr {B}, {A}, #63", f"csel {R}, {R}, {B}, eq",
           f"and {T}, {T}, {B}")
    store_ca(g)


def sradi(g):
    g.emit(f"asr {R}, {A}, {g.word('imm')}")
    shifted_out(g, g.word("imm"))
    store_ca(g)


def rotated(g, count):
    """ A = A's low word, twice, rotated right by the register count. """
    if g.bits == 64:
        g.emit(f"bfi {A}, {A}, #32, #32")
    g.alu("ror", A, A, count)


def rlwinm(g):
    rotated(g, g.word("sh"))
    g.alu("and", R, A, g.word("mask"))


def rlwnm(g):
    # The count is to the left, and of five bits, of which a 64-bit rotation
    # would take six.
    g.emit(f"neg {w(B)}, {w(B)}")
    if g.bits == 64:
        g.emit(f"and {w(B)}, {w(B)}, #31")
    rotated(g, B)
    g.alu("and", R, A, g.word("mask"))


def insert(g):
    """ R = A where the mask has ones, and the destination elsewhere. """
    g.get(R, "d")
    g.alu("eor", A, A, R)
    g.alu("and", A, A, g.word("mask"))
    g.alu("eor", R, R, A)


def rlwimi(g):
    rotated(g, g.word("sh"))
    insert(g)


def rldinm(g):
    g.emit(f"ror {A}, {A}, {g.word('sh')}")
    g.emit(f"and {R}, {A}, {g.word('mask')}")


def rldnm(g):
    g.emit(f"neg {w(B)}, {w(B)}", f"ror {A}, {A}, {B}",
           f"and {R}, {A}, {g.word('mask')}")


def rldimi(g):
    g.emit(f"ror {A}, {A}, {g.word('sh')}")
    insert(g)


def divide(op, bits):
    """ A division by zero leaves the dividend, as TCG's ops divide by 1 then,
    and so does the most negative number by -1. """
    def body(g):
        r, a, b = (g.reg(x, bits) for x in (R, A, B))
        g.emit(f"{op} {r}, {a}, {b}", f"cmp {b}, #0",
               f"csel {r}, {a}, {r}, eq")
    return body


# The second operands of adds and subtractions with constants.
MINUS_1 = object()
ZERO = object()


def second(g, imm=None):
    if imm is MINUS_1:
        g.emit(f"mov {B}, #-1")
    elif imm is ZERO:
        g.emit(f"mov {B}, #0")
    elif "imm" in g.spec.words:
        g.emit(f"mov {B}, {g.word('imm')}")
    else:
        g.get(B, "s2")


def arith(sub, carry_in, carry_out, imm=None):
    """ The adds and subtractions that set CA or OV: R = B + A or B + ~A + 1,
    or with CA in place of the 1, or added. In 32-bit mode the flags are those
    of a 32-bit sum, and OV32 and CA32 always are. """
    def body(g):
        s = {(0, 0): "adds", (0, 1): "adcs",
             (1, 0): "subs", (1, 1): "sbcs"}[sub, carry_in]
        overflow = "_o" in g.spec.name

        def flags(bits, dest):
            if carry_in:
                g.emit(f"cmp {w('x0')}, #1")
            args = (B, A) if sub else (A, B)
            g.emit(f"{s} {g.reg(dest, bits)}, " +
                   ", ".join(g.reg(x, bits) for x in args))

        if g.spec.name.startswith("neg"):
            g.emit(f"mov {B}, #0")
        else:
            second(g, imm)
        if carry_in:
            g.get("x0", "%[ca]")
        if g.bits == 64:
            flags(64, R)
            if g.mode == 64:
                # The 64-bit flags, then the 32-bit ones.
                if carry_out:
                    g.emit(f"cset {w(T)}, cs")
                    g.put(T, "%[ca]")
                if overflow:
                    g.emit("cset w13, vs")
            flags(32, T)
            if carry_out:
                if g.mode == 32:
                    g.set_ca("cs")
                else:
                    g.emit(f"cset {w(T)}, cs")
                    g.put(T, "%[ca32]")
            if overflow:
                g.emit(f"cset {w(T)}, vs")
                g.set_ov("x13" if g.mode == 64 else T, T)
        else:
            flags(32, R)
            if carry_out:
                g.set_ca("cs")
            if overflow:
                g.emit(f"cset {w(T)}, vs")
                g.set_ov(T)
    return body


def mullwo(g):
    g.emit(f"smull {R}, {w(A)}, {w(B)}", f"cmp {R}, {w(R)}, sxtw",
           f"cset {w(T)}, ne")
    g.set_ov(T)


def mulldo(g):
    g.emit(f"mul {R}, {A}, {B}", f"smulh {T}, {A}, {B}",
           f"cmp {T}, {R}, asr #63", f"cset {w(T)}, ne")
    g.set_ov(T)


def divide_o(op, bits):
    def body(g):
        a, b, t = (g.reg(x, bits) for x in (A, B, T))
        divide(op, bits)(g)
        if op == "sdiv":
            g.emit(f"mov {t}, #{1 << (bits - 1):#x}", f"cmp {a}, {t}",
                   f"ccmn {b}, #1, #0, eq", f"ccmp {b}, #0, #4, ne")
        g.emit(f"cset {w(T)}, eq")
        g.set_ov(T)
    return body


RR = ["d", "s1", "s2"]
RI = ["d", "s1", "imm"]
R1 = ["d", "s1"]

# What each instruction does by its name, the words it takes, and the forms it
# has: "r" with a record form, "R" only that. The first source is always in A,
# and the second, if "s2" is among the words, in B.
INT_OPS = {
    "add": (RR, simple("add"), "r"),
    "subf": (RR, subf, "r"),
    "and": (RR, simple("and"), "r"),
    "andc": (RR, simple("bic"), "r"),
    "or": (RR, simple("orr"), "r"),
    "orc": (RR, simple("orn"), "r"),
    "xor": (RR, simple("eor"), "r"),
    "nand": (RR, inverted("and"), "r"),
    "nor": (RR, inverted("orr"), "r"),
    "eqv": (RR, simple("eon"), "r"),
    "neg": (R1, unary("neg"), "r"),
    "extsb": (R1, extend("sxtb"), "r"),
    "extsh": (R1, extend("sxth"), "r"),
    "cntlzw": (R1, lambda g: g.emit(f"clz {w(R)}, {w(A)}"), "r"),
    "mr": (R1, unary("mov"), "r"),
    "mullw": (RR, mullw, "r"),
    "mulhw": (RR, mulhw("smull"), "r"),
    "mulhwu": (RR, mulhw("umull"), "r"),
    "divw": (RR, divide("sdiv", 32), "r"),
    "divwu": (RR, divide("udiv", 32), "r"),
    "slw": (RR, slw, "r"),
    "srw": (RR, srw, "r"),
    "sraw": (RR, sraw, "r"),
    "srawi": (RI, srawi, "r"),
    "addi": (RI, lambda g: g.alu("add", R, A, g.word("imm")), ""),
    "andi": (RI, lambda g: g.alu("and", R, A, g.word("imm")), "R"),
    "ori": (RI, lambda g: g.alu("orr", R, A, g.word("imm")), ""),
    "xori": (RI, lambda g: g.alu("eor", R, A, g.word("imm")), ""),
    "mulli": (RI, lambda g: g.alu("mul", R, A, g.word("imm")), ""),
    "rlwinm": (["d", "s1", "sh", "mask"], rlwinm, "r"),
    "rlwnm": (["d", "s1", "s2", "mask"], rlwnm, "r"),
    "rlwimi": (["d", "s1", "sh", "mask"], rlwimi, "r"),
}

INT_OPS_64 = {
    "extsw": (R1, extend("sxtw"), "r"),
    "cntlzd": (R1, unary("clz"), "r"),
    "cnttzw": (R1, cntzw, "r"),
    "cnttzd": (R1, cntzd, "r"),
    "mulld": (RR, simple("mul"), "r"),
    "mulhd": (RR, simple("smulh"), "r"),
    "mulhdu": (RR, simple("umulh"), "r"),
    "divd": (RR, divide("sdiv", 64), "r"),
    "divdu": (RR, divide("udiv", 64), "r"),
    "sld": (RR, shift_double("lsl"), "r"),
    "srd": (RR, shift_double("lsr"), "r"),
    "srad": (RR, srad, "r"),
    "sradi": (RI, sradi, "r"),
    "rldinm": (["d", "s1", "sh", "mask"], rldinm, "r"),
    "rldnm": (["d", "s1", "s2", "mask"], rldnm, "r"),
    "rldimi": (["d", "s1", "sh", "mask"], rldimi, "r"),
}

# Those that set CA or OV, by their name without and with OE. All but addic and
# subfic have record forms, and only addic. of these two.
ARITH_OPS = {
    "addc": (RR, arith(False, False, True), "r"),
    "adde": (RR, arith(False, True, True), "r"),
    "addme": (R1, arith(False, True, True, MINUS_1), "r"),
    "addze": (R1, arith(False, True, True, ZERO), "r"),
    "addic": (RI, arith(False, False, True), "r"),
    "subfc": (RR, arith(True, False, True), "r"),
    "subfe": (RR, arith(True, True, True), "r"),
    "subfme": (R1, arith(True, True, True, MINUS_1), "r"),
    "subfze": (R1, arith(True, True, True, ZERO), "r"),
    "subfic": (RI, arith(True, False, True), ""),
}
ARITH_OPS |= {f"{op}_o": v for op, v in ARITH_OPS.items() if "ic" not in op}
ARITH_OPS |= {
    "add_o": (RR, arith(False, False, False), "r"),
    "subf_o": (RR, arith(True, False, False), "r"),
    "neg_o": (R1, arith(True, False, False), "r"),
}

# The same, where the flags do not depend on the mode.
OVERFLOW_OPS = {
    "mullw_o": (RR, mullwo, "r"),
    "divw_o": (RR, divide_o("sdiv", 32), "r"),
    "divwu_o": (RR, divide_o("udiv", 32), "r"),
}
OVERFLOW_OPS_64 = {
    "mulld_o": (RR, mulldo, "r"),
    "divd_o": (RR, divide_o("sdiv", 64), "r"),
    "divdu_o": (RR, divide_o("udiv", 64), "r"),
}


def int_body(op, record, arithmetic):
    def body(g):
        g.get(A, "s1")
        if "s2" in g.spec.words and not arithmetic:
            g.get(B, "s2")
        op(g)
        g.put(R, "d")
        if record:
            g.record(R)
    return body


def load_imm(g):
    g.put(g.word("imm"), "d")


def isel(g):
    g.get32(T, "crs")
    g.get(A, "s1")
    g.get(B, "s2")
    g.emit(f"tst {w(T)}, {w(g.word('bit'))}")
    g.alu("csel", R, A, B, "ne")
    g.put(R, "d")


# Comparisons

def compare(signed, bits):
    def body(g):
        g.get(A, "s1")
        second(g)
        g.emit(f"cmp {g.reg(A, bits)}, {g.reg(B, bits)}")
        g.cr_field(signed)
        g.put32(T, "crd")
    return body


# The CR and the special registers

def cr_logic(op):
    """ Takes the bits' places from the low end of their fields. """
    def body(g):
        g.get32(A, "crs")
        g.get32(B, "crs2")
        g.get32(T, "crd")
        g.emit(f"lsr {w(A)}, {w(A)}, {w(g.word('bit'))}",
               f"lsr {w(B)}, {w(B)}, {w(g.word('bit2'))}",
               *op,
               f"lsr {w(B)}, {w(T)}, {w(g.word('sh'))}",
               f"eor {w(R)}, {w(R)}, {w(B)}",
               f"and {w(R)}, {w(R)}, #1",
               f"lsl {w(R)}, {w(R)}, {w(g.word('sh'))}",
               f"eor {w(T)}, {w(T)}, {w(R)}")
        g.put32(T, "crd")
    return body


def cr_op(op, invert=False):
    lines = [f"{op} {w(R)}, {w(A)}, {w(B)}"]
    return cr_logic(lines + ([f"mvn {w(R)}, {w(R)}"] if invert else []))


CR_OPS = {
    "crand": cr_op("and"),
    "crandc": cr_op("bic"),
    "creqv": cr_op("eon"),
    "crnand": cr_op("and", True),
    "crnor": cr_op("orr", True),
    "cror": cr_op("orr"),
    "crorc": cr_op("orn"),
    "crxor": cr_op("eor"),
}


def mfcr(g):
    g.emit(f"add {ADDR}, {g.env}, %[crf0]")
    for i in range(0, 8, 2):
        g.emit(f"ldp {w(A)}, {w(B)}, [{ADDR}, #{i * 4}]",
               f"orr {w(A)}, {w(B)}, {w(A)}, lsl #4",
               f"orr {w(R)}, {w(A)}, {w(R)}, lsl #8" if i else
               f"mov {w(R)}, {w(A)}")
    g.put(R, "d")


def mtcr(g):
    g.get32(R, "s1")
    g.emit(f"add {ADDR}, {g.env}, %[crf0]")
    for i in range(0, 8, 2):
        g.emit(f"ubfx {w(A)}, {w(R)}, #{28 - i * 4}, #4",
               f"ubfx {w(B)}, {w(R)}, #{24 - i * 4}, #4",
               f"stp {w(A)}, {w(B)}, [{ADDR}, #{i * 4}]")


def mfocrf(g):
    g.get32(A, "crs")
    g.emit(f"lsl {R}, {A}, {g.word('sh')}")
    g.put(R, "d")


def mtocrf(g):
    g.get32(A, "s1")
    g.emit(f"lsr {w(A)}, {w(A)}, {w(g.word('sh'))}",
           f"and {w(R)}, {w(A)}, #15")
    g.put32(R, "crd")


def mcrf(g):
    g.get32(R, "crs")
    g.put32(R, "crd")


def xer_bits(isa300):
    """ The parts of XER that have fields of their own, and their places. """
    return [("so", 31), ("ov", 30), ("ca", 29),
            *([("ov32", 19), ("ca32", 18)] if isa300 else [])]


def mfxer(isa300):
    def body(g):
        g.get(R, "%[xer]")
        for name, bit in xer_bits(isa300):
            g.get(A, f"%[{name}]")
            g.alu("orr", R, R, A, f"lsl #{bit}")
        g.put(R, "d")
    return body


def mtxer(g):
    g.get(R, "s1")
    g.mask32(B, R)
    for name, bit in xer_bits(True):
        g.emit(f"ubfx {w(A)}, {w(R)}, #{bit}, #1")
        g.put(A, f"%[{name}]")
        g.emit(f"bfi {w(B)}, wzr, #{bit}, #1")
    g.put(B, "%[xer]")


# Branches

def jump_to(name):
    """ The pc = LR or CTR; what goes there comes after. """
    def body(g):
        g.get(R, f"%[{name}]")
        g.emit(f"and {g.reg(R, g.mode)}, {g.reg(R, g.mode)}, #~3")
        g.put(R, "%[nip]")
    return body


def look_up(name):
    """ The same and what comes after it, or that alone if name is None: goes
    on with the TB there. """
    def body(g):
        if name:
            jump_to(name)(g)
        else:
            g.get(R, "%[nip]")
        g.emit(f"mov {ADDR}, {R}")
        g.lookup_tb(ADDR, "%[hflags]")
    return body


def branch(count, cond):
    """ A conditional branch: count is what CTR must be after it was
    decremented, "eq" or "ne" to 0, and cond, "ne" for a CR bit that must be
    set and "eq" for one that must be clear; None is without the test. The
    gadget goes on in the stream if the guest's branch is taken, as TCG's ops
    do, and to its label if not. """
    def body(g):
        if cond:
            g.get32(A, "crs")
        if count:
            g.get(R, "%[ctr]")
            g.alu("sub", R, R, "#1")
            g.put(R, "%[ctr]")
            g.emit(f"cmp {g.reg(R, g.mode)}, #0")
            if cond:
                # The CR bit decides unless CTR has already.
                g.emit(f"and {w(A)}, {w(A)}, {w(g.word('bit'))}",
                       f"ccmp {w(A)}, #0, #{4 if cond == 'ne' else 0}, "
                       f"{count}")
        else:
            g.emit(f"tst {w(A)}, {w(g.word('bit'))}")
        taken = cond or count
        set_cfar(g, taken)
        g.branch(rcg.ARM_INVERT[taken])
    return body


def set_cfar(g, taken):
    """ CFAR = the branch's address, for a CPU that has it, if it is taken.
    Leaves the flags. """
    if "cfar" in g.spec.words:
        g.get(B, "%[cfar]")
        g.emit(f"csel {B}, {g.word('cfar')}, {B}, {taken}")
        g.put(B, "%[cfar]")


def compare_branch(first, bit, taken):
    """ A comparison and the branch on the bit of its CR field that it does or
    does not set, "lt", "gt" or "eq", without going through the field. """
    signed = not first.name.startswith("cmpl")
    arm = bit if signed else {"lt": "lo", "gt": "hi", "eq": "eq"}[bit]
    arm = arm if taken else rcg.ARM_INVERT[arm]

    def body(g):
        first.body(g)
        set_cfar(g, arm)
        g.branch(rcg.ARM_INVERT[arm])
    return body


# Loads and stores

def load(width, signed, bswap):
    def body(g):
        g.address()
        g.load(A, ADDR, width, signed=signed, bswap=bswap)
        g.put(A, "d")
        g.update()
    return body


def store(width, bswap):
    def body(g):
        g.get(A, "s3")
        g.address()
        g.store(A, ADDR, width, bswap=bswap)
        g.update()
    return body


class PPC(rcg.Target):
    """ The gadgets of 32-bit guests, and what 64-bit ones share. """

    bits = 32
    table = "rcg-table-ppc.c.inc"
    files = ("ppc_int", "ppc_mem")
    narrow = ("d", "a", "s1", "s2", "s3", "disp",
              "crd", "crs", "crs2")
    word_names = (*narrow, "imm", "sh", "mask", "bit", "bit2", "cfar",
                  *rcg.LOOKUP_WORDS)
    operands = {
        **{name: f"offsetof(CPUPPCState, {name})" for name in STATE
           if name != "cfar"},
        **{f"crf{i}": f"offsetof(CPUPPCState, crf[{i}])" for i in range(8)},
        **rcg.LOOKUP_OPERANDS,
        "hflags": "offsetof(CPUPPCState, hflags)",
        "access_int": "ACCESS_INT",
    }

    class body_class(Body):
        pass

    def __init__(self):
        super().__init__()
        self.harness = rcg.TctiHarness("goto_tb")
        self.specs = list(self.make())

    def gadgets(self):
        return self.specs

    def modes(self, name, words, body, **kw):
        """ The gadget, and that of 32-bit mode where there is another. """
        yield Gadget(name, words, body, **kw)
        if self.bits == 64:
            yield Gadget(name, words, body, narrow=True, **kw)

    def make(self):
        yield from self.integer()
        yield from self.control()
        yield from self.branches()
        yield from self.memory()

    def integer(self):
        ops = {**INT_OPS, **OVERFLOW_OPS}
        if self.bits == 64:
            ops |= {**INT_OPS_64, **OVERFLOW_OPS_64}
        for table, arithmetic in ((ops, False), (ARITH_OPS, True)):
            for name, (words, op, forms) in table.items():
                # The flags of these depend on the mode, and CR0 always does.
                plain = self.modes if arithmetic else self.one
                if forms != "R":
                    yield from plain(name, words,
                                     int_body(op, False, arithmetic))
                if forms:
                    yield from self.modes(f"{name}_rc", words,
                                          int_body(op, True, arithmetic))
        yield Gadget("li", ["d", "imm"], load_imm)
        if self.bits == 64:
            yield Gadget("isel", ["d", "s1", "s2", "crs", "bit"], isel)

    @staticmethod
    def one(name, words, body):
        yield Gadget(name, words, body)

    def control(self):
        for bits in (32, 64) if self.bits == 64 else (32,):
            size = "w" if bits == 32 else "d"
            for signed, name in ((True, f"cmp{size}"), (False, f"cmpl{size}")):
                for cmp in (Gadget(name, ["crd", "s1", "s2"],
                                   compare(signed, bits)),
                            Gadget(f"{name}i", ["crd", "s1", "imm"],
                                   compare(signed, bits))):
                    yield cmp
                    yield from self.compare_branches(cmp)
        for name, body in CR_OPS.items():
            yield Gadget(name, ["crd", "crs", "crs2", "bit", "bit2", "sh"],
                         body)
        yield Gadget("mfxer", ["d"], mfxer(False))
        if self.bits == 64:
            yield Gadget("mfxer_300", ["d"], mfxer(True))
        yield Gadget("mtxer", ["s1"], mtxer)
        yield Gadget("mcrf", ["crd", "crs"], mcrf)
        yield Gadget("mfcr", ["d"], mfcr)
        yield Gadget("mtcr", ["s1"], mtcr)
        yield Gadget("mfocrf", ["d", "crs", "sh"], mfocrf)
        yield Gadget("mtocrf", ["crd", "s1", "sh"], mtocrf)

    def compare_branches(self, cmp):
        """ In the order that rcg_branch() counts on. """
        for cfar in ([], ["cfar"]) if self.bits == 64 else ([],):
            for bit in ("lt", "gt", "eq"):
                for taken in (False, True):
                    yield Gadget(f"{cmp.name}_{'b' if taken else 'bn'}{bit}"
                                 f"{'_cfar' if cfar else ''}",
                                 cmp.words + cfar,
                                 compare_branch(cmp, bit, taken),
                                 first=cmp, branches=True)

    def branches(self):
        for name in ("lr", "ctr"):
            yield from self.modes(f"to_{name}", [], jump_to(name))
            yield from self.modes(f"look_up_{name}", rcg.LOOKUP_WORDS,
                                  look_up(name))
        yield Gadget("look_up_nip", rcg.LOOKUP_WORDS, look_up(None))
        for cfar in (False, True) if self.bits == 64 else (False,):
            suffix = "_cfar" if cfar else ""
            words = ["cfar"] if cfar else []
            for cond, name in (("ne", "bt"), ("eq", "bf")):
                yield Gadget(name + suffix, ["crs", "bit", *words],
                             branch(None, cond), branches=True)
            for count, n in (("ne", "bdnz"), ("eq", "bdz")):
                yield from self.modes(n + suffix, words, branch(count, None),
                                      branches=True)
                for cond, c in (("ne", "t"), ("eq", "f")):
                    yield from self.modes(n + c + suffix,
                                          ["crs", "bit", *words],
                                          branch(count, cond), branches=True)

    def memory(self):
        loads = [(8, False), (16, False), (16, True), (32, False)]
        stores = [8, 16, 32]
        if self.bits == 64:
            loads += [(32, True), (64, False)]
            stores += [64]
        for form in ("d", "x", "du", "xu"):
            words = ["s1", "disp" if form[0] == "d" else "s2"]
            words += ["a"] if form[1:] else []
            words += ["oi", "tlb"]
            for order in ("be", "le"):
                # Only the instructions that reverse the bytes, which are of
                # this form, make such accesses in a big-endian guest.
                if order == "le" and self.bits == 32 and form != "x":
                    continue
                for width, signed in loads:
                    if order == "le" and (width == 8 or
                                          signed and self.bits == 32):
                        continue
                    if form == "du" and width == 32 and signed:
                        continue        # there is no lwau
                    yield from self.modes(
                        f"l{width}{'s' if signed else 'u'}_{order}_{form}",
                        ["d", *words], load(width, signed, order == "be"),
                        loads=True, access="access_int")
                for width in stores:
                    if order == "le" and width == 8:
                        continue
                    yield from self.modes(
                        f"st{width}_{order}_{form}", ["s3", *words],
                        store(width, order == "be"),
                        stores=True, access="access_int")

    def file(self, spec):
        kind = "mem" if spec.accesses_memory else "int"
        return f"ppc{'' if self.bits == 32 else 64}_{kind}"

    def write(self, g):
        g.spec.body(g)

    def state(self, spec):
        """ The names of STATE and CRFS that a gadget reads, and writes: from
        its code. A gadget that writes some only in its slow path also reads
        it, as it leaves it alone otherwise. Then whether it reads what it
        writes to "d" or "crd". """
        g = self.body(spec, rcg.CheckHarness())
        ins, outs = set(), set()
        for line in g.hot + g.cold:
            for name in re.findall(r"%\[(\w+)\]", line):
                if name not in STATE + CRFS:
                    continue
                if line.startswith("add"):
                    # The base of all eight fields.
                    (outs if any(x.startswith("stp") for x in g.hot)
                     else ins).update(CRFS)
                elif line.startswith("ldr"):
                    ins.add(name)
                else:
                    assert line.startswith("str"), line
                    outs.add(name)
                    if line in g.cold:
                        ins.add(name)
        return ins, outs, bool(g.reads & {"d", "crd"})

    def write_table(self, out):
        super().write_table(out)
        p = lambda *a: print(*a, file=out)
        p("\n/* The globals that gadgets reach by themselves. */")
        p("enum {")
        names = STATE + CRFS
        for i, name in enumerate(names):
            p(f"    RCG_STATE_{name.upper()} = {i},")
        p("};\n")
        p("""/*
 * For each gadget, a mask of those that it reads and one of those that it
 * writes; whether it reads its destination; how far on in the table is the one
 * for 32-bit mode; and for the plain form of an instruction, those with OE and
 * with Rc.
 */
static const struct {
    uint32_t in, out;
    bool reads_dest;
    uint8_t narrow, oe, rc;
} rcg_info[] = {""")
        index = {spec.name: i for i, spec in enumerate(self.specs)}
        for i, spec in enumerate(self.specs):
            ins, outs, reads_dest = self.state(spec)
            bits = lambda s: hex(sum(1 << names.index(n) for n in s))
            to = lambda suffix: index.get(spec.name + suffix, i) - i
            p(f"    {{ {bits(ins)}, {bits(outs)}, "
              f"{'true' if reads_dest else 'false'}, "
              f"{to('_n')}, {to('_o')}, {to('_rc')} }},")
        p("};\n")
        self.write_accesses(p, index)

    # Each of these writes a table with p, which prints a line of it. index has
    # the gadgets' places in rcg_gadgets[] by their names.

    @staticmethod
    def write_accesses(p, index):
        p("/* The integer loads and stores by the MemOp, whether they reverse "
          "the bytes,\n * whether they store, whether they are indexed and "
          "whether they update. */")
        p("static const uint16_t rcg_ldst[2][2][2][2][MO_SSIZE + 1] = {")
        for name in index:
            m = re.fullmatch(r"(l|st)(\d+)(s?)u?_(be|le)_([dx])(u?)", name)
            if m:
                kind, width, sign, order, form, update = m.groups()
                size = {8: 0, 16: 1, 32: 2, 64: 3}[int(width)]
                orders = "1" if order == "be" else "0"
                orders = "10" if width == "8" else orders
                for bswap in orders:
                    for s in [" | MO_SIGN" if sign else ""] + (
                            [" | MO_SIGN"] if kind == "st" or size == 3
                            else []):
                        p(f"    [{form == 'x':d}][{update == 'u':d}]"
                          f"[{kind == 'st':d}][{bswap}][MO_{8 << size}{s}] = "
                          f"RCG_G_{name.upper()},")
        p("};\n")


class PPC64(PPC):
    """ The gadgets of 64-bit guests. """

    bits = 64
    table = "rcg-table-ppc64.c.inc"
    files = ("ppc64_int", "ppc64_mem")
    operands = {**PPC.operands, "cfar": "offsetof(CPUPPCState, cfar)"}

    class body_class(Body):
        bits = 64


if __name__ == "__main__":
    rcg.main({"ppc": PPC, "ppc64": PPC64}, __doc__)
