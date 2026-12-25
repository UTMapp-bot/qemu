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
         "fpscr", "access_type")
CRFS = tuple(f"crf{i}" for i in range(8))


class Gadget(rcg.Gadget):
    """ A gadget with what write() needs to know of it:

    body    a function that writes it with a Body
    narrow  whether it is the _n one
    access  the ACCESS_* that a fault of its reports
    calls   whether it may call a helper of the target's, which can raise an
            exception and change FPSCR """

    body = None
    narrow = False
    access = None
    calls = False

    def __init__(self, name, words, body, narrow=False, access=None,
                 calls=False, **kw):
        super().__init__(name + ("_n" if narrow else ""), words, **kw)
        self.body = body
        self.narrow = narrow
        self.access = access
        self.calls = calls


class Body(rcg.Body):
    """ What the gadgets have in common. bits is the size of a register of
    the guest, target_ulong, and mode that of the mode the CPU is in. """

    bits = 32
    helper_prefix = "target_ppc_helper_"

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


# Floating point
#
# The host's FPU gives what softfloat gives, and leaves nothing to tell FPSCR
# but FPRF and FI, if FPSCR is as CPUPPCState.fp_host says and the result is
# normal. The gadgets then record the instruction in fp_deferred, from which
# FPSCR is worked out if it is ever read. In any other case, a helper does the
# instruction the way that TCG's ops do.

def get_fprs(g, *words):
    """ d0 and on = the FPRs. """
    for i, word in enumerate(words):
        g.emit(f"ldr d{i}, [{g.env}, {g.word(word)}]")


def put_fpr(g, value):
    """ The FPR = the x or d register value, and the rest of its VSR = 0. """
    zero = "xzr"
    if value[0] == "d":
        zero = "d16"
        g.emit("movi d16, #0")
    g.emit(f"add {T}, {g.env}, {g.word('fd')}", f"stp {zero}, {value}, [{T}]")


class Slow:
    """ The slow path of an FP gadget, which calls the helper, with args for
    x1 and on, and leaves the rest of the gadget out. """

    def __init__(self, g, helper, args):
        self.g, self.helper, self.args = g, helper, args
        self.label, self.join = g._labels()

    def check_state(self, bit=0):
        """ To the slow path unless FPSCR allows arithmetic on the host's
        FPU, or, for bit 1, comparisons. """
        self.g.emit(f"ldr {w(T)}, [{self.g.env}, %[fp_host]]",
                    f"tbz {w(T)}, #{bit}, {self.label}f")

    def on(self, cond):
        self.g.emit(f"b.{cond} {self.label}f")

    def end(self):
        self.g.emit(f"{self.join}:")
        self.g.call_helper(self.label, self.join, self.helper, self.args,
                           raises=True)


def fp_slow(g, op, nb):
    """ That of an instruction with nb operands which sets an FPR. """
    return Slow(g, "rcg_fp",
                [f"mov w1, %[{op}]", f"mov w2, {w(g.word('fd'))}",
                 *(f"mov w{3 + i}, {w(g.word(f's{i + 1}'))}"
                   for i in range(nb))])


def defer(g, op, nb):
    """ Records the instruction with its operands from d0 on. """
    g.emit(f"add {T}, {g.env}, %[fp_deferred]",
           f"str d0, [{T}]" if nb == 1 else f"stp d0, d1, [{T}]",
           *([f"str d2, [{T}, #16]"] if nb == 3 else []),
           f"mov {w(A)}, %[{op}]", f"str {w(A)}, [{T}, %[deferred_word]]")


def round_single(g, slow):
    """ Rounds d3, which is the result of a double operation, to single.
    Rounding twice gives what rounding once does unless the first ends half
    way between two singles. The range is that where no single is tiny or
    overflows, but for its ends: what has the least exponent of a normal
    single may have been tiny before it was rounded, which sets UX. """
    g.emit(f"fmov {R}, d3",
           f"ubfx {T}, {R}, #52, #11", f"sub {w(T)}, {w(T)}, #0x382",
           f"cmp {w(T)}, #0xfc")
    slow.on("hs")
    g.emit(f"lsl {T}, {R}, #35", f"negs {T}, {T}")
    slow.on("vs")
    g.emit("fcvt s3, d3", "fcvt d3, s3")


def check_double(g, slow, tiny_is_exact=False):
    """ To the slow path if d3 is an infinity or a NaN, or could have been
    tiny before rounding, as one with the least exponent may. A sum that is
    tiny is exact. """
    g.emit(f"fmov {R}, d3", f"ubfx {T}, {R}, #52, #11")
    if tiny_is_exact:
        g.emit(f"cmp {w(T)}, #0x7ff")
        slow.on("eq")
    else:
        g.emit(f"sub {w(T)}, {w(T)}, #2", f"cmp {w(T)}, #0x7fc")
        slow.on("hi")


def fp_arith(op, nb, insn, single=False, tiny_is_exact=False):
    """ insn are the lines that make d3 of d0 to d2. """
    def body(g):
        slow = fp_slow(g, op, nb)
        get_fprs(g, *("s1", "s2", "s3")[:nb])
        slow.check_state()
        g.emit(*insn)
        if single:
            round_single(g, slow)
        else:
            check_double(g, slow, tiny_is_exact)
        defer(g, op, nb)
        put_fpr(g, "d3")
        slow.end()
    return body


def frsqrte(op, insn, single=False):
    """ Of an operand that is positive and finite. """
    def body(g):
        slow = fp_slow(g, op, 1)
        get_fprs(g, "s1")
        slow.check_state()
        g.emit(f"fmov {A}, d0", f"cbz {A}, {slow.label}f",
               f"lsr {T}, {A}, #52", f"cmp {w(T)}, #0x7ff")
        slow.on("hs")
        g.emit(*insn)
        if single:
            round_single(g, slow)
        defer(g, op, 1)
        put_fpr(g, "d3")
        slow.end()
    return body


def fcfid(g):
    slow = fp_slow(g, "fp_fcfid", 1)
    slow.check_state()
    get_fprs(g, "s1")
    g.emit("scvtf d3, d0")
    defer(g, "fp_fcfid", 1)
    put_fpr(g, "d3")
    slow.end()


def fcti(op, insn, limit):
    """ limit is the exponent from which numbers may be out of range. This
    sets FI but not FPRF. """
    def body(g):
        slow = fp_slow(g, op, 1)
        slow.check_state()
        get_fprs(g, "s1")
        g.emit(f"fmov {A}, d0", f"ubfx {T}, {A}, #52, #11",
               f"cmp {w(T)}, #{limit:#x}")
        slow.on("hs")
        g.emit(f"{insn} {R}, d0", f"scvtf d1, {R}", "fcmp d1, d0",
               f"cset {w(A)}, ne", f"orr {w(A)}, {w(A)}, #0x10",
               f"add {T}, {g.env}, %[fp_deferred]",
               f"strb {w(A)}, [{T}, %[deferred_fi]]")
        put_fpr(g, R)
        slow.end()
    return body


def fcmp(ordered):
    """ FPCC gets what the CR field does, and FI is cleared. """
    def body(g):
        slow = Slow(g, "rcg_fcmp",
                    [f"mov w1, #{int(ordered)}", f"mov w2, {w(g.word('crd'))}",
                     f"mov w3, {w(g.word('s1'))}",
                     f"mov w4, {w(g.word('s2'))}"])
        slow.check_state(1)
        get_fprs(g, "s1", "s2")
        g.emit("fcmp d0, d1")
        slow.on("vs")
        g.emit(f"mov {w(T)}, #2", f"csinc {w(T)}, {w(T)}, wzr, ne",
               f"cset {w(R)}, mi", f"lsl {w(T)}, {w(T)}, {w(R)}",
               f"lsl {w(R)}, {w(T)}, #1")
        g.put32(R, "crd")
        g.emit(f"orr {w(R)}, {w(R)}, #0x10101010",
               f"add {T}, {g.env}, %[fp_deferred]",
               f"strh {w(R)}, [{T}, %[deferred_fpcc]]")
        slow.end()
    return body


def fp_move(insn):
    def body(g):
        g.emit(f"ldr {R}, [{g.env}, {g.word('s1')}]", *insn)
        put_fpr(g, R)
    return body


def fsel(g):
    get_fprs(g, "s1", "s2", "s3")
    g.emit("fcmp d0, #0.0", "fcsel d3, d1, d2, ge")
    put_fpr(g, "d3")


FP_ABC = ["fd", "s1", "s2", "s3"]
FP_AB = ["fd", "s1", "s2"]
FP_B = ["fd", "s1"]

# The instructions by their PPC_FP_* names.
FP_OPS = {
    "fadd": (FP_AB, ["fadd d3, d0, d1"]),
    "fsub": (FP_AB, ["fsub d3, d0, d1"]),
    "fmul": (FP_AB, ["fmul d3, d0, d1"]),
    "fdiv": (FP_AB, ["fdiv d3, d0, d1"]),
    "fmadd": (FP_ABC, ["fmadd d3, d0, d1, d2"]),
    "fmsub": (FP_ABC, ["fnmsub d3, d0, d1, d2"]),
    "fnmadd": (FP_ABC, ["fnmadd d3, d0, d1, d2"]),
    "fnmsub": (FP_ABC, ["fmsub d3, d0, d1, d2"]),
}
FP_MOVES = {
    "fmr": [],
    "fneg": [f"eor {R}, {R}, #0x8000000000000000"],
    "fabs": [f"and {R}, {R}, #0x7fffffffffffffff"],
    "fnabs": [f"orr {R}, {R}, #0x8000000000000000"],
}


def load_fp(width, bswap):
    def body(g):
        g.address()
        g.load(A, ADDR, width, bswap=bswap)
        if width == 32:
            # The host makes a quiet NaN of a signaling one, so do NaNs apart.
            nan, join = g._labels()
            g.emit(f"fmov s0, {w(A)}", "fcmp s0, s0", f"b.vs {nan}f",
                   "fcvt d0, s0", f"{join}:")
            g.cold += [f"{nan}:", f"ubfx {R}, {A}, #0, #31",
                       f"lsl {R}, {R}, #29",
                       f"orr {R}, {R}, #0x7ff0000000000000",
                       f"lsr {w(T)}, {w(A)}, #31", f"bfi {R}, {T}, #63, #1",
                       f"fmov d0, {R}", f"b {join}b"]
            put_fpr(g, "d0")
        else:
            put_fpr(g, A)
        g.update()
    return body


def store_fp(width, bswap, as_integer=False):
    def body(g):
        if width == 32 and not as_integer:
            # A single converts to itself. Of any other number, the bits that
            # a normal single has are stored, or if it is smaller those that
            # are left when it is shifted to the exponent of a denormal.
            other, normal = g._labels()
            join, _ = g._labels()
            get_fprs(g, "s3")
            g.emit("fcvt s1, d0", "fcvt d2, s1", "fcmp d2, d0",
                   f"b.ne {other}f", f"fmov {w(A)}, s1", f"{join}:")
            g.cold += [f"{other}:", f"fmov {A}, d0",
                       f"ubfx {T}, {A}, #52, #11", f"cmp {w(T)}, #896",
                       f"b.hi {normal}f",
                       f"mov {R}, #926", f"sub {T}, {R}, {T}",
                       f"cmp {T}, #63", f"mov {R}, #63",
                       f"csel {T}, {T}, {R}, ls",
                       f"ubfx {R}, {A}, #0, #52",
                       f"orr {R}, {R}, #0x10000000000000",
                       f"lsr {R}, {R}, {T}", f"lsr {A}, {A}, #63",
                       f"orr {w(A)}, {w(R)}, {w(A)}, lsl #31", f"b {join}b",
                       f"{normal}:", f"lsr {R}, {A}, #62",
                       f"ubfx {A}, {A}, #29, #30",
                       f"bfi {w(A)}, {w(R)}, #30, #2", f"b {join}b"]
        else:
            g.emit(f"ldr {A}, [{g.env}, {g.word('s3')}]")
        g.define(A)
        g.address()
        g.store(A, ADDR, width, bswap=bswap)
        g.update()
    return body


# AltiVec
#
# A vector register is 16 bytes of env, one 128-bit number of the host's: the
# guest's element i of n is lane n - 1 - i. What treats all elements alike is
# the host's instruction. A pair of registers with vA on the left is {vB, vA}
# for a lookup, and vB comes first where the host interleaves or narrows two.

VX = ["vd", "v1", "v2"]
VA = ["vd", "v1", "v2", "v3"]
VB = ["vd", "v2"]
ARRANGE = {8: "16b", 16: "8h", 32: "4s"}


def vec(insn, bits, dest="v3", *args):
    """ An instruction on whole vectors with lanes of bits. """
    a = ARRANGE[bits]
    return f"{insn} " + ", ".join(f"{x}.{a}" for x in
                                  (dest, *(args or ("v0", "v1"))))


def logic(insn, *args):
    return f"{insn} " + ", ".join(f"{x}.16b" for x in args)


def changed(bits, wrapped):
    """ v4 has ones if v3 is not wrapped, the result without saturation. """
    return [*wrapped, logic("eor", "v4", "v4", "v3")]


def shift(insn, bits, right):
    return [f"movi v2.{ARRANGE[bits]}, #{bits - 1}",
            logic("and", "v1", "v1", "v2"),
            *([vec("neg", bits, "v1", "v1")] if right else []),
            vec(insn, bits)]


def rotate(bits):
    return [f"movi v2.{ARRANGE[bits]}, #{bits - 1}",
            logic("and", "v1", "v1", "v2"),
            vec("ushl", bits, "v3", "v0", "v1"),
            f"movi v2.{ARRANGE[bits]}, #{bits}", vec("sub", bits, "v1", "v1",
                                                     "v2"),
            vec("ushl", bits, "v0", "v0", "v1"),
            logic("orr", "v3", "v3", "v0")]


def pack_saturating(bits, signed_from, signed_to):
    """ Both of twice the bits, vB below, to bits. """
    insn = {(0, 0): "uqxtn", (1, 0): "sqxtun", (1, 1): "sqxtn"}[signed_from,
                                                               signed_to]
    half = {8: "8b", 16: "4h"}[bits]
    n, wide = ARRANGE[bits], ARRANGE[bits * 2]
    lines = [f"{insn} v3.{half}, v1.{wide}", f"{insn}2 v3.{n}, v0.{wide}",
             # The upper halves, which are 0 or the sign if nothing is lost.
             f"uzp2 v4.{n}, v1.{n}, v0.{n}"]
    if signed_to:
        lines += [f"uzp1 v5.{n}, v1.{n}, v0.{n}",
                  logic("eor", "v5", "v5", "v3"),
                  f"sshr v2.{n}, v3.{n}, #{bits - 1}",
                  logic("eor", "v4", "v4", "v2"),
                  logic("orr", "v4", "v4", "v5")]
    return lines


def multiply(bits, signed, even):
    n = ARRANGE[bits]
    half = {8: "8b", 16: "4h"}[bits]
    pick = "uzp2" if even else "uzp1"
    return [f"{pick} v0.{n}, v0.{n}, v0.{n}", f"{pick} v1.{n}, v1.{n}, v1.{n}",
            f"{'s' if signed else 'u'}mull v3.{ARRANGE[bits * 2]}, "
            f"v0.{half}, v1.{half}"]


MSUM_UBM = ["umull v4.8h, v0.8b, v1.8b", "umull2 v5.8h, v0.16b, v1.16b",
            "uaddlp v4.4s, v4.8h", "uaddlp v5.4s, v5.8h",
            "addp v4.4s, v4.4s, v5.4s", "add v3.4s, v4.4s, v2.4s"]
MSUM_MBM = ["sxtl v4.8h, v0.8b", "sxtl2 v5.8h, v0.16b", "uxtl v6.8h, v1.8b",
            "uxtl2 v7.8h, v1.16b", "mul v4.8h, v4.8h, v6.8h",
            "mul v5.8h, v5.8h, v7.8h", "saddlp v4.4s, v4.8h",
            "saddlp v5.4s, v5.8h", "addp v4.4s, v4.4s, v5.4s",
            "add v3.4s, v4.4s, v2.4s"]


def msum_half(s):
    return [f"{s}mull v4.4s, v0.4h, v1.4h", f"{s}mull2 v5.4s, v0.8h, v1.8h"]


def msum_half_saturating(s):
    return [*msum_half(s), f"{s}addlp v4.2d, v4.4s", f"{s}addlp v5.2d, v5.4s",
            f"{s}addw v4.2d, v4.2d, v2.2s", f"{s}addw2 v5.2d, v5.2d, v2.4s",
            f"{s}qxtn v3.2s, v4.2d", f"{s}qxtn2 v3.4s, v5.2d",
            # Both halves differ from what the result extends to.
            "uzp2 v6.4s, v4.4s, v5.4s", "uzp1 v4.4s, v4.4s, v5.4s",
            logic("eor", "v4", "v4", "v3"),
            *(["sshr v5.4s, v3.4s, #31", logic("eor", "v6", "v6", "v5")]
              if s == "s" else []),
            logic("orr", "v4", "v4", "v6")]


def mul_high_add(insn):
    return ["smull v4.4s, v0.4h, v1.4h", "smull2 v5.4s, v0.8h, v1.8h",
            f"{insn} v4.4s, v4.4s, #15", f"{insn} v5.4s, v5.4s, #15",
            "saddw v4.4s, v4.4s, v2.4h", "saddw2 v5.4s, v5.4s, v2.8h",
            "sqxtn v3.4h, v4.4s", "sqxtn2 v3.8h, v5.4s",
            "uzp1 v4.8h, v4.8h, v5.8h", logic("eor", "v4", "v4", "v3")]


# By the instruction's name: the low 11 bits of the opcode, or 6 for a VA one;
# the words; and the lines, which make v3 of vA in v0, vB in v1 and vC in v2.
# A third element says that v4 is not 0 if it saturated.
VEC_OPS = {
    "vsel": (42, VA, [logic("bsl", "v2", "v1", "v0"),
                      logic("mov", "v3", "v2")]),
    "vmladduhm": (34, VA, ["mla v2.8h, v0.8h, v1.8h",
                           logic("mov", "v3", "v2")]),
    "vmsumubm": (36, VA, MSUM_UBM),
    "vmsummbm": (37, VA, MSUM_MBM),
    "vmsumuhm": (38, VA, [*msum_half("u"), "addp v4.4s, v4.4s, v5.4s",
                          "add v3.4s, v4.4s, v2.4s"]),
    "vmsumshm": (40, VA, [*msum_half("s"), "addp v4.4s, v4.4s, v5.4s",
                          "add v3.4s, v4.4s, v2.4s"]),
    "vmsumuhs": (39, VA, msum_half_saturating("u"), True),
    "vmsumshs": (41, VA, msum_half_saturating("s"), True),
    "vmhaddshs": (32, VA, mul_high_add("sshr"), True),
    "vmhraddshs": (33, VA, mul_high_add("srshr"), True),
    # The index counts from the other end.
    "vperm": (43, VA, ["movi v3.16b, #31", logic("bic", "v3", "v3", "v2"),
                       logic("mov", "v2", "v0"),
                       "tbl v3.16b, {v1.16b, v2.16b}, v3.16b"]),
    "vaddcuw": (384, VX, ["add v2.4s, v0.4s, v1.4s",
                          "cmhi v3.4s, v0.4s, v2.4s",
                          "ushr v3.4s, v3.4s, #31"]),
    "vsubcuw": (1408, VX, ["cmhs v3.4s, v0.4s, v1.4s",
                           "ushr v3.4s, v3.4s, #31"]),
    "vand": (1028, VX, [logic("and", "v3", "v0", "v1")]),
    "vandc": (1092, VX, [logic("bic", "v3", "v0", "v1")]),
    "vor": (1156, VX, [logic("orr", "v3", "v0", "v1")]),
    "vxor": (1220, VX, [logic("eor", "v3", "v0", "v1")]),
    "vnor": (1284, VX, [logic("orr", "v3", "v0", "v1"),
                        logic("mvn", "v3", "v3")]),
    "vpkuhum": (14, VX, ["uzp1 v3.16b, v1.16b, v0.16b"]),
    "vpkuwum": (78, VX, ["uzp1 v3.8h, v1.8h, v0.8h"]),
    "vpkuhus": (142, VX, pack_saturating(8, False, False), True),
    "vpkuwus": (206, VX, pack_saturating(16, False, False), True),
    "vpkshus": (270, VX, pack_saturating(8, True, False), True),
    "vpkswus": (334, VX, pack_saturating(16, True, False), True),
    "vpkshss": (398, VX, pack_saturating(8, True, True), True),
    "vpkswss": (462, VX, pack_saturating(16, True, True), True),
    "vupkhsb": (526, VB, ["sxtl2 v3.8h, v1.16b"]),
    "vupkhsh": (590, VB, ["sxtl2 v3.4s, v1.8h"]),
    "vupklsb": (654, VB, ["sxtl v3.8h, v1.8b"]),
    "vupklsh": (718, VB, ["sxtl v3.4s, v1.4h"]),
    # The sums across keep their results in the lowest lanes of what they sum.
    "vsum4ubs": (1544, VX, ["uaddlp v0.8h, v0.16b", "uaddlp v0.4s, v0.8h",
                            "uqadd v3.4s, v0.4s, v1.4s",
                            *changed(32, ["add v4.4s, v0.4s, v1.4s"])], True),
    "vsum4sbs": (1800, VX, ["saddlp v0.8h, v0.16b", "saddlp v0.4s, v0.8h",
                            "sqadd v3.4s, v0.4s, v1.4s",
                            *changed(32, ["add v4.4s, v0.4s, v1.4s"])], True),
    "vsum4shs": (1608, VX, ["saddlp v0.4s, v0.8h",
                            "sqadd v3.4s, v0.4s, v1.4s",
                            *changed(32, ["add v4.4s, v0.4s, v1.4s"])], True),
    "vsum2sws": (1672, VX, ["saddlp v0.2d, v0.4s", "xtn v1.2s, v1.2d",
                            "saddw v0.2d, v0.2d, v1.2s", "sqxtn v3.2s, v0.2d",
                            "sxtl v4.2d, v3.2s",
                            logic("eor", "v4", "v4", "v0"),
                            "uxtl v3.2d, v3.2s"], True),
    "vsumsws": (1928, VX, ["saddlv d0, v0.4s", "sxtl v1.2d, v1.2s",
                           "add d0, d0, d1", "sqxtn s3, d0",
                           "sxtl v4.2d, v3.2s", "eor v4.8b, v4.8b, v0.8b"],
                True),
}
for bits, i in ((8, 0), (16, 64), (32, 128)):
    s = {8: "b", 16: "h", 32: "w"}[bits]
    VEC_OPS |= {
        f"vaddu{s}m": (0 + i, VX, [vec("add", bits)]),
        f"vsubu{s}m": (1024 + i, VX, [vec("sub", bits)]),
        **{f"v{op}{sign}{s}s":
           (base + i, VX, [vec(insn, bits),
                           *changed(bits, [vec(op, bits, "v4", "v0", "v1")])],
            True)
           for op, sign, base, insn in (("add", "u", 512, "uqadd"),
                                        ("add", "s", 768, "sqadd"),
                                        ("sub", "u", 1536, "uqsub"),
                                        ("sub", "s", 1792, "sqsub"))},
        f"vavgu{s}": (1026 + i, VX, [vec("urhadd", bits)]),
        f"vavgs{s}": (1282 + i, VX, [vec("srhadd", bits)]),
        f"vmaxu{s}": (2 + i, VX, [vec("umax", bits)]),
        f"vmaxs{s}": (258 + i, VX, [vec("smax", bits)]),
        f"vminu{s}": (514 + i, VX, [vec("umin", bits)]),
        f"vmins{s}": (770 + i, VX, [vec("smin", bits)]),
        f"vrl{s}": (4 + i, VX, rotate(bits)),
        f"vsl{s}": (260 + i, VX, shift("ushl", bits, False)),
        f"vsr{s}": (516 + i, VX, shift("ushl", bits, True)),
        f"vsra{s}": (772 + i, VX, shift("sshl", bits, True)),
        f"vmrgh{s}": (12 + i, VX, [vec("zip2", bits, "v3", "v1", "v0")]),
        f"vmrgl{s}": (268 + i, VX, [vec("zip1", bits, "v3", "v1", "v0")]),
        f"vcmpequ{s}": (6 + i, VX, [vec("cmeq", bits)]),
        f"vcmpgtu{s}": (518 + i, VX, [vec("cmhi", bits)]),
        f"vcmpgts{s}": (774 + i, VX, [vec("cmgt", bits)]),
    }
    if bits < 32:
        VEC_OPS |= {
            f"vmulou{s}": (8 + i, VX, multiply(bits, False, False)),
            f"vmulos{s}": (264 + i, VX, multiply(bits, True, False)),
            f"vmuleu{s}": (520 + i, VX, multiply(bits, False, True)),
            f"vmules{s}": (776 + i, VX, multiply(bits, True, True)),
        }

# Floating point, whose helpers take env, vD and the operands. The host's
# result is softfloat's, with VSCR[NJ] or without, if every operand is 0,
# normal or an infinity, and so is the result, but for the smallest normal
# number, which may have been less before it was rounded. As above, with the
# registers that the operands and a result to check are in.
VEC_FP_OPS = {
    "vmaddfp": (46, VA, "012", True, ["fmla v1.4s, v0.4s, v2.4s",
                                      logic("mov", "v3", "v1")]),
    "vnmsubfp": (47, VA, "012", True, ["fneg v1.4s, v1.4s",
                                       "fmla v1.4s, v0.4s, v2.4s",
                                       "fneg v3.4s, v1.4s"]),
    "vaddfp": (10, VX, "01", True, [vec("fadd", 32)]),
    "vsubfp": (74, VX, "01", True, [vec("fsub", 32)]),
    "vmaxfp": (1034, VX, "01", False, [vec("fmax", 32)]),
    "vminfp": (1098, VX, "01", False, [vec("fmin", 32)]),
    "vrefp": (266, VB, "1", True, ["fmov v3.4s, #1.0",
                                   vec("fdiv", 32, "v3", "v3", "v1")]),
    "vrsqrtefp": (330, VB, "1", True, ["fsqrt v2.4s, v1.4s",
                                       "fmov v3.4s, #1.0",
                                       vec("fdiv", 32, "v3", "v3", "v2")]),
    "vrfin": (522, VB, "1", False, ["frintn v3.4s, v1.4s"]),
    "vrfiz": (586, VB, "1", False, ["frintz v3.4s, v1.4s"]),
    "vrfip": (650, VB, "1", False, ["frintp v3.4s, v1.4s"]),
    "vrfim": (714, VB, "1", False, ["frintm v3.4s, v1.4s"]),
    "vcmpeqfp": (198, VX, "01", False, [vec("fcmeq", 32)]),
    "vcmpgefp": (454, VX, "01", False, [vec("fcmge", 32)]),
    "vcmpgtfp": (710, VX, "01", False, [vec("fcmgt", 32)]),
}


def load_vectors(g):
    for word, reg in (("v1", "q0"), ("v2", "q1"), ("v3", "q2")):
        if word in g.spec.words:
            g.emit(f"ldr {reg}, [{g.env}, {g.word(word)}]")


def store_vector(g):
    g.emit(f"str q3, [{g.env}, {g.word('vd')}]")


def saturated(g):
    """ VSCR[SAT] gathers v4. """
    g.emit(f"add {T}, {g.env}, %[vscr_sat]", f"ldr q5, [{T}]",
           logic("orr", "v5", "v5", "v4"), f"str q5, [{T}]")


def record_vector(g):
    """ CR6 = whether all lanes of v3 are true, and whether none is. """
    g.emit("umaxv s4, v3.4s", "uminv s5, v3.4s", f"fmov {w(A)}, s4",
           f"fmov {w(B)}, s5", f"cmn {w(B)}, #1", f"cset {w(R)}, eq",
           f"cmp {w(A)}, #0", f"cset {w(T)}, eq", f"lsl {w(T)}, {w(T)}, #1",
           f"orr {w(R)}, {w(T)}, {w(R)}, lsl #3")
    g.put32(R, "%[crf6]")


def vector(lines, sat=False, record=False):
    def body(g):
        load_vectors(g)
        g.emit(*lines)
        store_vector(g)
        if sat:
            saturated(g)
        if record:
            record_vector(g)
    return body


def vector_fp(name, lines, operands, result, record=False):
    def body(g):
        slow, join = g._labels()
        load_vectors(g)
        # v7 has ones in the lanes where all is well.
        g.emit("movi v16.4s, #0x80, lsl #16")
        for i, op in enumerate(operands):
            to = "v7" if i == 0 else "v6"
            g.emit(f"facge {to}.4s, v{op}.4s, v16.4s",
                   f"fcmeq v5.4s, v{op}.4s, #0.0", logic("orr", to, to, "v5"))
            if i:
                g.emit(logic("and", "v7", "v7", "v6"))
        g.emit(*lines)
        if result:
            g.emit("facgt v6.4s, v3.4s, v16.4s", "fcmeq v5.4s, v3.4s, #0.0",
                   logic("orr", "v6", "v6", "v5"),
                   logic("and", "v7", "v7", "v6"))
        g.emit("uminv s7, v7.4s", f"fmov {w(T)}, s7", f"cbz {w(T)}, {slow}f")
        store_vector(g)
        if record:
            record_vector(g)
        g.emit(f"{join}:")
        g.call_helper(slow, join, name + ("_dot" if record else ""),
                      [f"add x{i + 1}, x14, {g.word(word)}"
                       for i, word in enumerate(g.spec.words)])
    return body


def to_float(insn):
    """ Scales what it converts by the power of 2 in the low half of "imm",
    which is exact. """
    def body(g):
        load_vectors(g)
        g.emit(f"dup v2.4s, {w(g.word('imm'))}", f"{insn} v3.4s, v1.4s",
               "fmul v3.4s, v3.4s, v2.4s")
        store_vector(g)
    return body


def from_float(signed):
    """ The host saturates, and gives 0 for a NaN. What is not less than -1
    is 0 as an unsigned number, and not out of its range. """
    def body(g):
        load_vectors(g)
        g.emit(f"dup v2.4s, {w(g.word('imm'))}", "fmul v1.4s, v1.4s, v2.4s",
               f"{'fcvtzs' if signed else 'fcvtzu'} v3.4s, v1.4s",
               "movi v4.4s, #0x4f, lsl #24",             # 2^31
               *(["fcmge v5.4s, v1.4s, v4.4s", "fneg v4.4s, v4.4s",
                  "fcmgt v4.4s, v4.4s, v1.4s"] if signed else
                 ["fadd v4.4s, v4.4s, v4.4s", "fcmge v5.4s, v1.4s, v4.4s",
                  "fmov v4.4s, #-1.0", "fcmge v4.4s, v4.4s, v1.4s"]),
               logic("orr", "v4", "v4", "v5"))
        store_vector(g)
        saturated(g)
    return body


def splat(bits):
    """ Of a lane, whose offset is "v2". """
    def body(g):
        g.emit(f"add {T}, {g.env}, {g.word('v2')}",
               f"ld1r {{v3.{ARRANGE[bits]}}}, [{T}]")
        store_vector(g)
    return body


def splat_imm(g):
    g.emit(f"dup v3.2d, {g.word('imm')}")
    store_vector(g)


def vsldoi(g):
    """ The bytes of {vB, vA} that the table says. """
    g.load_table("q2")
    g.emit(f"ldr q0, [{g.env}, {g.word('v2')}]",
           f"ldr q1, [{g.env}, {g.word('v1')}]",
           "tbl v3.16b, {v0.16b, v1.16b}, v2.16b")
    store_vector(g)


def shift_bytes(left):
    """ vslo and vsro: the table is the lanes' own numbers. """
    def body(g):
        g.load_table("q2")
        g.emit(f"ldr q0, [{g.env}, {g.word('v1')}]",
               f"ldr {B}, [{g.env}, {g.word('v2')}]",
               f"ubfx {w(B)}, {w(B)}, #3, #4", f"dup v1.16b, {w(B)}",
               vec("sub" if left else "add", 8, "v2", "v2", "v1"),
               "tbl v3.16b, {v0.16b}, v2.16b")
        store_vector(g)
    return body


def shift_bits(left):
    """ vsl and vsr, by the low three bits of vB. """
    def body(g):
        g.emit(f"ldr {T}, [{g.env}, {g.word('v2')}]",
               f"add {R}, {g.env}, {g.word('v1')}", f"ldp {A}, {B}, [{R}]",
               f"and {T}, {T}, #7", f"mov {R}, #63", f"sub {R}, {R}, {T}")
        if left:
            g.emit(f"lsr {ADDR}, {A}, #1", f"lsr {ADDR}, {ADDR}, {R}",
                   f"lsl {A}, {A}, {T}", f"lsl {B}, {B}, {T}",
                   f"orr {B}, {B}, {ADDR}")
        else:
            g.emit(f"lsl {ADDR}, {B}, #1", f"lsl {ADDR}, {ADDR}, {R}",
                   f"lsr {A}, {A}, {T}", f"lsr {B}, {B}, {T}",
                   f"orr {A}, {A}, {ADDR}")
        g.emit(f"add {R}, {g.env}, {g.word('vd')}", f"stp {A}, {B}, [{R}]")
    return body


def shift_control(g):
    """ lvsl and lvsr: "mask" is the low half of the bytes for an address that
    is aligned, "imm" the upper one, and "sh" what a byte more adds. """
    g.address()
    g.emit(f"and {ADDR}, {ADDR}, #15", f"mul {T}, {ADDR}, {g.word('sh')}",
           f"add {A}, {g.word('mask')}, {T}", f"add {B}, {g.word('imm')}, {T}",
           f"add {R}, {g.env}, {g.word('vd')}", f"stp {A}, {B}, [{R}]")


def load_vector(bswap):
    def body(g):
        g.address()
        g.emit(f"and {ADDR}, {ADDR}, #~15")
        g.load128(A, B, ADDR, False)
        g.emit(f"add {R}, {g.env}, {g.word('vd')}")
        if bswap:
            g.emit(f"rev {A}, {A}", f"rev {B}, {B}", f"stp {B}, {A}, [{R}]")
        else:
            g.emit(f"stp {A}, {B}, [{R}]")
    return body


def store_vector_mem(bswap):
    def body(g):
        g.emit(f"add {R}, {g.env}, {g.word('v3')}", f"ldp {A}, {B}, [{R}]")
        lo, hi = A, B
        if bswap:
            g.emit(f"rev {A}, {A}", f"rev {B}, {B}")
            lo, hi = B, A
        g.define(A, B)
        g.address()
        g.emit(f"and {ADDR}, {ADDR}, #~15")
        g.store128(lo, hi, ADDR, False)
    return body


# The cases of tests/tcg/ppc/system/rcg-insns.c: the text of an instruction,
# what its operands are (enum rcg_kind there), and a number that goes with it.

IMMEDIATES = {
    **dict.fromkeys(("addi", "addic", "subfic", "mulli"),
                    (0, 1, -1, 0x7fff, -0x8000, 0x1234)),
    **dict.fromkeys(("ori", "xori"), (0, 1, 0x8000, 0xffff)),
    "andi": (0, 1, 0x8000, 0xffff),
    "srawi": (0, 1, 7, 31),
    "sradi": (0, 1, 31, 32, 63),
}
ROTATIONS = [(sh, mb, me) for sh in (0, 1, 8, 31)
             for mb, me in ((0, 31), (0, 30), (24, 31), (8, 15), (31, 0),
                            (20, 3), (16, 16))]
DOUBLE_ROTATIONS = [(sh, m) for sh in (0, 1, 32, 63) for m in (0, 1, 31, 32,
                                                               63)]


def asm_forms(name, words):
    """ What the assembler calls the instruction of an op, and its operands
    after the destination, for each case. """
    if name == "rlwinm" or name == "rlwimi":
        return [(name, f"%d,4,{sh},{mb},{me}") for sh, mb, me in ROTATIONS]
    if name == "rlwnm":
        return [(name, f"%d,4,5,{mb},{me}") for sh, mb, me in ROTATIONS
                if sh == 1]
    if name == "rldinm":
        return [(op, f"%d,4,{sh},{m}") for op in ("rldicl", "rldicr", "rldic")
                for sh, m in DOUBLE_ROTATIONS]
    if name == "rldimi":
        return [(name, f"%d,4,{sh},{m}") for sh, m in DOUBLE_ROTATIONS]
    if name == "rldnm":
        return [(op, f"%d,4,5,{m}") for op in ("rldcl", "rldcr")
                for m in (0, 1, 31, 32, 63)]
    if "imm" in words:
        forms = [(name, f"%d,4,{imm}") for imm in IMMEDIATES[name]]
        if name in ("ori", "xori", "andi"):
            forms += [(name + "s", ops) for _, ops in forms]
        return forms
    if "s2" in words:
        return [(name, "%d,4,5"), (name, "%d,5,4"), (name, "%d,4,4")]
    return [(name, "%d,4")]


class PPC(rcg.Target):
    """ The gadgets of 32-bit guests, and what 64-bit ones share. """

    bits = 32
    table = "rcg-table-ppc.c.inc"
    files = ("ppc_int", "ppc_mem", "ppc_fp", "ppc_vec")
    narrow = ("d", "fd", "vd", "v1", "v2", "v3", "a", "s1", "s2", "s3", "disp",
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
        "access_float": "ACCESS_FLOAT",
        "vscr_sat": "offsetof(CPUPPCState, vscr_sat)",
        "fp_host": "offsetof(CPUPPCState, fp_host)",
        "fp_deferred": "offsetof(CPUPPCState, fp_deferred)",
        **{f"deferred_{x}": f"offsetof(PPCDeferredFp, {x})"
           for x in ("word", "fpcc", "fi")},
        **{f"fp_{op}": f"PPC_FP_{op.upper()}"
           for op in (*FP_OPS, *(f"{op}s" for op in FP_OPS), "frsp", "fres",
                      "frsqrte", "fsqrt", "fsqrts", "fcfid", "fctiw",
                      "fctiwz", "fctid", "fctidz")},
    }
    assumptions = (
        "offsetof(PPCDeferredFp, a) != 0",
        "offsetof(PPCDeferredFp, b) != 8",
        "offsetof(PPCDeferredFp, c) != 16",
        "offsetof(PPCDeferredFp, op) != offsetof(PPCDeferredFp, word)",
        "offsetof(PPCDeferredFp, fi) != offsetof(PPCDeferredFp, fpcc) + 1",
        "PPC_FP_VALID != 0x10",
        "PPC_FP_HOST_ARITH != 1 << 0",
        "PPC_FP_HOST_NO_TRAP != 1 << 1",
    )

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
        yield from self.fp()
        yield from self.altivec()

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

    def fp(self):
        for op, (words, insn) in FP_OPS.items():
            for single in (False, True):
                name = op + ("s" if single else "")
                yield Gadget(name, words, fp_arith(
                    f"fp_{name}", len(words) - 1, insn, single,
                    op in ("fadd", "fsub")), calls=True)
        for name, body in {
            "frsp": fp_arith("fp_frsp", 1, ["fmov d3, d0"], True),
            "fres": fp_arith("fp_fres", 1, ["fmov d3, #1.0",
                                            "fdiv d3, d3, d0"], True),
            "frsqrte": frsqrte("fp_frsqrte", ["fsqrt d2, d0", "fmov d3, #1.0",
                                              "fdiv d3, d3, d2"]),
            # Up to half a unit less than the largest number, as it may round
            # up to one too many, and so to the next power of two.
            "fctiw": fcti("fp_fctiw", "fcvtns", 0x41d),
            "fctiwz": fcti("fp_fctiwz", "fcvtzs", 0x41e),
            **({"fsqrt": frsqrte("fp_fsqrt", ["fsqrt d3, d0"]),
                "fsqrts": frsqrte("fp_fsqrts", ["fsqrt d3, d0"], True),
                "fctid": fcti("fp_fctid", "fcvtns", 0x43e),
                "fctidz": fcti("fp_fctidz", "fcvtzs", 0x43e),
                "fcfid": fcfid} if self.bits == 64 else {}),
        }.items():
            yield Gadget(name, FP_B, body, calls=True)
        for name in ("fcmpu", "fcmpo"):
            yield Gadget(name, ["crd", "s1", "s2"], fcmp(name == "fcmpo"),
                         calls=True)
        for name, insn in FP_MOVES.items():
            yield Gadget(name, FP_B, fp_move(insn))
        yield Gadget("fsel", FP_ABC, fsel)
        for form in ("d", "x", "du", "xu"):
            words = ["s1", "disp" if form[0] == "d" else "s2"]
            words += ["a"] if form[1:] else []
            words += ["oi", "tlb"]
            for order in ("be", "le") if self.bits == 64 else ("be",):
                bswap = order == "be"
                for kind, width in (("s", 32), ("d", 64)):
                    yield from self.modes(
                        f"lf{kind}_{order}_{form}", ["fd", *words],
                        load_fp(width, bswap),
                        loads=True, access="access_float")
                    yield from self.modes(
                        f"stf{kind}_{order}_{form}", ["s3", *words],
                        store_fp(width, bswap),
                        stores=True, access="access_float")
                if form == "x":
                    yield from self.modes(
                        f"stfiw_{order}_x", ["s3", *words],
                        store_fp(32, bswap, True),
                        stores=True, access="access_float")

    def altivec(self):
        for name, (_, words, lines, *sat) in VEC_OPS.items():
            yield Gadget(name, words, vector(lines, bool(sat)))
            if name.startswith("vcmp"):
                yield Gadget(f"{name}_rc", words, vector(lines, record=True))
        for name, (_, words, operands, result, lines) in VEC_FP_OPS.items():
            yield Gadget(name, words,
                         vector_fp(name, lines, operands, result))
            if name.startswith("vcmp"):
                yield Gadget(f"{name}_rc", words,
                             vector_fp(name, lines, operands, result, True))
        for name, body in {
            "vcfsx": to_float("scvtf"), "vcfux": to_float("ucvtf"),
            "vctsxs": from_float(True), "vctuxs": from_float(False),
        }.items():
            yield Gadget(name, ["vd", "v2", "imm"], body)
        for bits, s in ((8, "b"), (16, "h"), (32, "w")):
            yield Gadget(f"vsplt{s}", ["vd", "v2"], splat(bits))
        yield Gadget("vsplti", ["vd", "imm"], splat_imm)
        yield Gadget("vsldoi", VX, vsldoi, has_table=True)
        yield Gadget("vslo", VX, shift_bytes(True), has_table=True)
        yield Gadget("vsro", VX, shift_bytes(False), has_table=True)
        yield Gadget("vsl", VX, shift_bits(True))
        yield Gadget("vsr", VX, shift_bits(False))
        yield from self.modes("lvs", ["vd", "s1", "s2", "sh", "mask", "imm"],
                              shift_control)
        for order in ("be", "le") if self.bits == 64 else ("be",):
            words = ["s1", "s2", "oi", "tlb"]
            yield from self.modes(f"lvx_{order}", ["vd", *words],
                                  load_vector(order == "be"),
                                  loads=True, access="access_int")
            yield from self.modes(f"stvx_{order}", ["v3", *words],
                                  store_vector_mem(order == "be"),
                                  stores=True, access="access_int")

    def int_cases(self):
        tables = [INT_OPS, OVERFLOW_OPS, ARITH_OPS]
        if self.bits == 64:
            tables += [INT_OPS_64, OVERFLOW_OPS_64]
        for table in tables:
            for name, (words, _, forms) in table.items():
                op, oe = (name[:-2], "o") if name[-2:] == "_o" else (name, "")
                for insn, operands in asm_forms(op, words):
                    for rc in {"": ("",), "r": ("", "."), "R": (".",)}[forms]:
                        for d in (3, 4, 5) if "s2" in words else (3, 4):
                            yield (f"{insn}{oe}{rc} " +
                                   operands.replace("%d", str(d)), "REG",
                                   int("s2" in words))
        for imm in (0, 1, -1, 0x7fff, -0x8000):
            yield f"li 3,{imm}", "REG", 0
            yield f"lis 3,{imm}", "REG", 0

    def control_cases(self):
        for size in ("w", "d") if self.bits == 64 else ("w",):
            for crf in (0, 2, 7):
                yield f"cmp{size} {crf},4,5", "REG", 1
                yield f"cmpl{size} {crf},4,5", "REG", 1
            for imm in (0, 1, 0x7fff):
                yield f"cmp{size}i 1,4,{imm}", "REG", 0
                yield f"cmpl{size}i 1,4,{imm}", "REG", 0
            yield f"cmp{size}i 6,4,-1", "REG", 0
            yield f"cmpl{size}i 6,4,0xffff", "REG", 0
        for op in CR_OPS:
            for bits in ("0,1,2", "7,4,28", "31,31,0", "6,6,6", "9,30,9"):
                yield f"{op} {bits}", "CRS", 1
        for bit in (0, 6, 31):
            yield f"isel 3,4,5,{bit}", "CRS", 1
            yield f"isel 3,0,5,{bit}", "CRS", 1
        for insn in ("mcrf 1,5", "mcrf 7,0", "mfcr 3", "mtcrf 0xff,4",
                     "mtcrf 0x84,4", "mfxer 3", "mtxer 4", "mflr 3", "mtlr 4",
                     "mfctr 3", "mtctr 4", "mfsprg 3,2", "mtsprg 2,4",
                     "mfmsr 3",
                     *(f"mfocrf 3,{1 << n}" for n in (0, 3, 7)),
                     *(f"mtcrf {1 << n},4" for n in (0, 3, 7)),
                     *(f"mtocrf {1 << n},4" for n in (0, 3, 7))):
            yield insn, "CRS", 0

    def branch_cases(self):
        """ A branch that is taken skips the first instruction after it, and
        CFAR tells it apart from others. """
        end = "; li 6,1; " + ("mfspr 8,28" if self.bits == 64 else "nop")
        for bo in (0, 2, 4, 8, 10, 12, 16, 18, 20):
            for bi in (0, 6, 31) if not bo & 0x10 else (0,):
                kind = "JUMP" if bo & 4 else "COUNT"
                yield f"bc {bo},{bi},.+8{end}", kind, 0
                yield f"bcl {bo},{bi},.+8{end}", kind, 0
                yield f"bclr {bo},{bi}{end}", kind, 0
                yield f"bclrl {bo},{bi}{end}", kind, 0
                if bo & 4:
                    yield f"bcctr {bo},{bi}{end}", "JUMP", 0
                    yield f"bcctrl {bo},{bi}{end}", "JUMP", 0
        # After what may join them: the same field or another, and an add
        for size in ("w", "d") if self.bits == 64 else ("w",):
            for op, b in ((f"cmp{size}", "5"), (f"cmpl{size}", "5"),
                          (f"cmp{size}i", "-1"), (f"cmpl{size}i", "0x7fff")):
                for bit in range(4):
                    for bo in (4, 12):
                        yield f"{op} 1,4,{b}; bc {bo},{4 + bit},.+8{end}", \
                            "PAIR", 0
                yield f"{op} 1,4,{b}; bc 12,{bit},.+8{end}", "PAIR", 0
                yield f"{op} 1,4,{b}; bcl 12,4,.+8{end}", "PAIR", 0
                yield f"{op} 1,4,{b}; bclr 12,4{end}", "PAIR", 0
                yield f"{op} 1,4,{b}; bc 8,4,.+8{end}", "PAIR", 0
        yield f"add 3,4,5; bc 12,0,.+8{end}", "PAIR", 0
        yield f"cmpw 0,4,5; nop; bc 12,0,.+8{end}", "PAIR", 0
        yield f"b .+8{end}", "JUMP", 0
        yield f"bl .+8{end}", "JUMP", 0

    def mem_cases(self):
        loads = ["lbz", "lhz", "lha", "lwz"]
        stores = ["stb", "sth", "stw"]
        if self.bits == 64:
            loads += ["lwa", "ld"]
            stores += ["std"]
        for op in loads + stores:
            for disp in (8, 0, -0x8000, 0x7ffc):
                yield f"{op} 3,{disp}(4)", "MEM_D", disp
                if disp and op != "lwa":
                    yield f"{op}u 3,{disp}(4)", "MEM_D", disp
            yield f"{op} 4,8(4)", "MEM_D", 8
            yield f"{op}x 3,4,5", "MEM_X", 0
            yield f"{op}x 3,0,5", "MEM_0X", 0
            yield f"{op}x 4,4,5", "MEM_X", 0
            yield f"{op}x 5,4,5", "MEM_X", 0
            yield f"{op}ux 3,4,5", "MEM_X", 0
        yield "stwu 4,-16(4)", "MEM_D", -16
        yield "stwux 4,4,5", "MEM_X", 0
        # The forms that QEMU takes for illegal.
        yield "lwzu 4,8(4)", "MEM_D", 8
        for op in ["lhbrx", "lwbrx", "sthbrx", "stwbrx"] + (
                ["ldbrx", "stdbrx"] if self.bits == 64 else []):
            yield f"{op} 3,4,5", "MEM_X", 0
            yield f"{op} 3,0,5", "MEM_0X", 0

    def fp_cases(self):
        ops = []
        for op, (words, _) in FP_OPS.items():
            for s in ("", "s"):
                args = {2: "%d,4,5", 3: "%d,4,5,6"}[len(words) - 1]
                ops += [(f"{op}{s}", args, 1), (f"{op}{s}.", args, 1)]
        ops += [("fsel", "%d,4,5,6", 1), ("fsel.", "%d,4,5,6", 1)]
        for op in ("frsp", "fres", "frsqrte", "fctiw", "fctiwz", *FP_MOVES,
                   *(("fsqrt", "fsqrts", "fctid", "fctidz", "fcfid")
                     if self.bits == 64 else ())):
            ops += [(op, "%d,4", 0), (f"{op}.", "%d,4", 0)]
        for op, args, two in ops:
            for d in (3, 4, 5) if two and op[-1] != "." else (3, 4):
                yield f"{op} {args.replace('%d', str(d))}", "FP", two
            if op[-1] != ".":
                # f0 is 1: this is exact, and hides all but the sticky bits.
                yield f"{op} {args.replace('%d', '3')}; fadd 7,0,0", "FP", two
        for op in ("fcmpu", "fcmpo"):
            yield f"{op} 1,4,5", "FP", 1
            yield f"{op} 7,5,4", "FP", 1
        # What reads FPSCR, or only some of it, after a gadget left it alone;
        # and what changes a part of what the one before did.
        for after in ("mffs 7", "mcrfs 2,4", "mcrfs 3,3", "mtfsb1 31",
                      "mtfsb0 6", "mtfsfi 7,1", "mtfsf 1,5", "fcmpu 1,4,5",
                      "fctiwz 7,6", "fmr. 7,3", "fadd. 7,3,3", "fneg 7,3",
                      "fmuls 7,3,5", "fcmpo 1,5,6; mffs 7",
                      "fctiwz 7,5; fcmpu 1,4,5",
                      *(("fcmpu 1,0,0; xsmaxdp 7,4,5",
                         "mtfsfi 6,0; mtfsfi 0,0; fcmpu 1,0,0; xsmaxdp 7,4,5",
                         "fctiwz 7,6; xsmaxdp 7,4,5",
                         "fcmpu 1,0,0; xvcvsxdsp 7,4")
                        if self.bits == 64 else ()),
                      *(("xsadddp 7,4,5", "xscmpudp 1,4,5", "xsmaxdp 7,4,5",
                         "xststdcdp 1,4,127", "xscmpexpdp 1,4,5", "dadd 7,4,5",
                         "dcmpu 1,4,5", "xsrdpi 7,4")
                        if self.bits == 64 else ())):
            yield f"fadd 3,4,5; {after}", "FP", 1
            yield f"fdivs 3,4,5; {after}", "FP", 1

    def fp_mem_cases(self):
        for op in ("lfs", "lfd", "stfs", "stfd"):
            for disp in (8, 0, -0x8000):
                yield f"{op} 3,{disp}(4)", "FMEM_D", disp
                yield f"{op}u 3,{disp}(4)", "FMEM_D", disp
            yield f"{op}x 3,4,5", "FMEM_X", 0
            yield f"{op}x 3,0,5", "FMEM_0X", 0
            yield f"{op}ux 3,4,5", "FMEM_X", 0
        yield "stfiwx 3,4,5", "FMEM_X", 0
        yield "stfiwx 3,0,5", "FMEM_0X", 0

    def vec_cases(self):
        """ With all combinations of the destination and a source. """
        ops = {name: v[1] for name, v in {**VEC_OPS, **VEC_FP_OPS}.items()}
        ops |= {name: VX for name in ("vsl", "vsr", "vslo", "vsro")}
        fp = {*VEC_FP_OPS}
        for name, words in ops.items():
            args = {3: "4,5", 4: "4,5,6", 2: "5"}[len(words)]
            if words is VA and name in fp:
                args = "4,6,5"
            for rc in ("", ".") if name.startswith("vcmp") else ("",):
                for d in (3, 4, 5, 6) if words is VA else (3, 4, 5):
                    yield (f"{name}{rc} {d},{args}",
                           "VFP" if name in fp else "VEC", 1)
        for sh in range(16):
            yield f"vsldoi 3,4,5,{sh}", "VEC", 1
        yield "vsldoi 4,4,4,8", "VEC", 1
        yield "vsldoi 5,4,5,3", "VEC", 1
        for name, n in (("b", 16), ("h", 8), ("w", 4)):
            for i in (0, 1, n - 2, n - 1):
                yield f"vsplt{name} 3,5,{i}", "VEC", 0
            yield f"vsplt{name} 5,5,1", "VEC", 0
            for i in (0, 1, 15, -1, -16):
                yield f"vspltis{name} 3,{i}", "VEC", 0
        for name in ("vcfsx", "vcfux"):
            for i in (0, 1, 16, 31):
                yield f"{name} 3,5,{i}", "VEC", 0
                yield f"vct{name[3]}xs 3,5,{i}", "VFP", 0
        yield "vandc 3,4,5; mfvscr 7", "VEC", 1
        yield "vaddsws 3,4,5; mfvscr 7", "VEC", 1
        yield "vexptefp 3,5", "VFP", 0
        yield "vlogefp 3,5", "VFP", 0
        yield "vcmpbfp. 3,4,5", "VFP", 1
        yield "vpkpx 3,4,5", "VEC", 1
        for op in ("lvsl", "lvsr"):
            yield f"{op} 3,4,5", "REG", 1
            yield f"{op} 3,0,5", "REG", 1
        for op in ("lvx", "stvx", "lvxl", "stvxl", "lvebx", "stvewx"):
            yield f"{op} 3,4,5", "VMEM_X", 0
            yield f"{op} 3,0,5", "VMEM_0X", 0

    def insn_cases(self):
        yield from self.fp_cases()
        yield from self.fp_mem_cases()
        yield from self.int_cases()
        yield from self.control_cases()
        yield from self.branch_cases()
        yield from self.mem_cases()

    @property
    def tests(self):
        return {"insns": lambda out: self.write_cases(self.insn_cases(), out),
                "vec": lambda out: self.write_cases(self.vec_cases(), out)}

    @staticmethod
    def write_cases(cases, out):
        rcg.write_cases(
            cases, out, "rcg_",
            lambda c, name: [f"extern const uint32_t {name}[];",
                             f'asm(".machine push; .machine any\\n"',
                             f'    "{name}: {c[0]}; trap\\n"',
                             f'    ".machine pop");'],
            lambda c, name: f'"{c[0].partition("; li")[0]}", {name}, '
                            f'RCG_{c[1]}, {c[2]}')

    def file(self, spec):
        name = spec.name
        if name[0] == "v" or name[:3] in ("lvs", "lvx", "stv"):
            kind = "vec"
        elif name[0] == "f" or re.match("(lf|stf)[sdi]", name):
            kind = "fp"
        else:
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
        if spec.calls:
            ins.add("fpscr")
            outs.add("fpscr")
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
 * writes; whether it reads its destination, and whether it calls a helper that
 * may raise an exception; how far on in the table is the one for 32-bit mode;
 * and for the plain form of an instruction, those with OE and with Rc.
 */
static const struct {
    uint32_t in, out;
    bool reads_dest, raises;
    uint8_t narrow, oe, rc;
} rcg_info[] = {""")
        index = {spec.name: i for i, spec in enumerate(self.specs)}
        for i, spec in enumerate(self.specs):
            ins, outs, reads_dest = self.state(spec)
            bits = lambda s: hex(sum(1 << names.index(n) for n in s))
            to = lambda suffix: index.get(spec.name + suffix, i) - i
            p(f"    {{ {bits(ins)}, {bits(outs)}, "
              f"{'true' if reads_dest else 'false'}, "
              f"{'true' if spec.calls else 'false'}, "
              f"{to('_n')}, {to('_o')}, {to('_rc')} }},")
        p("};\n")
        self.write_accesses(p, index)
        self.write_fp_ops(p, index)
        self.write_altivec_ops(p)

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

    def write_fp_ops(self, p, index):
        p("/* The FP instructions that set FPSCR. */")
        p("static const uint16_t rcg_fp_ops[] = {")
        for name in index:
            if f"fp_{name}" in self.operands:
                p(f"    [PPC_FP_{name.upper()}] = RCG_G_{name.upper()},")
        p("};\n")
        p("/* The FP loads and stores by whether they are indexed, update, "
          "store, reverse\n * the bytes, and are of a double. */")
        p("static const uint16_t rcg_ldst_fp[2][2][2][2][2] = {")
        for name in index:
            m = re.fullmatch(r"(l|st)f([sd])_(be|le)_([dx])(u?)", name)
            if m:
                kind, size, order, form, update = m.groups()
                p(f"    [{form == 'x':d}][{update == 'u':d}]"
                  f"[{kind == 'st':d}][{order == 'be':d}][{size == 'd':d}] = "
                  f"RCG_G_{name.upper()},")
        p("};\n")

    @staticmethod
    def write_altivec_ops(p):
        p("/* The AltiVec instructions of VX, VXR and VA form that take only "
          "registers, by\n * the low 11 bits of the opcode; of a VA one, the "
          "upper five are vC. */")
        p("static const uint16_t rcg_altivec_ops[2048] = {")
        for name, (xo, words, *_) in {**VEC_OPS, **VEC_FP_OPS}.items():
            for i in range(32 if words is VA else 1):
                p(f"    [{xo + i * 64}] = RCG_G_{name.upper()},")
            if name.startswith("vcmp"):
                p(f"    [{xo + 1024}] = RCG_G_{name.upper()}_RC,")
        p("};")


class PPC64(PPC):
    """ The gadgets of 64-bit guests. """

    bits = 64
    table = "rcg-table-ppc64.c.inc"
    files = ("ppc64_int", "ppc64_mem", "ppc64_fp", "ppc64_vec")
    operands = {**PPC.operands, "cfar": "offsetof(CPUPPCState, cfar)"}

    class body_class(Body):
        bits = 64


if __name__ == "__main__":
    rcg.main({"ppc": PPC, "ppc64": PPC64}, __doc__)
