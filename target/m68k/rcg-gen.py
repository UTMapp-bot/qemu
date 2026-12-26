#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
""" RCG's gadget generator for m68k guests.

It writes the gadgets that rcg.c.inc puts in place of the TCG ops of an
instruction. docs/devel/tcg-rcg.rst describes RCG.

A name here is the instruction's, then _b, _w or _l for its size, and then a
letter or two for each operand, the source first:

  r       a register
  i       an immediate
  d       memory at a register plus a displacement; the register may be one
          that reads as 0, so absolute and pc-relative addresses are this too
  p m     memory at a register that is incremented after the access, or
          decremented before it
  xw xl   memory at a register plus a displacement and a scaled index, the low
          word of a register or all of it

A gadget leaves the condition codes as TCG's ops do: in the CC_OP state that
the translator is in after the instruction, see CCOp in cpu.h. It writes no
register or flag before the last access that may fault.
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
# offset: the field of CPUM68KState. The translator learns from the table
# which of them a gadget reads and writes.
STATE = {
    "pc": "pc", "a7": "aregs[7]", "cc_op": "cc_op", "x": "cc_x", "n": "cc_n",
    "v": "cc_v", "c": "cc_c", "z": "cc_z",
}

SIZES = {"b": 8, "w": 16, "l": 32}
MEMORY = ("d", "p", "m", "xw", "xl")
# How the translator tells the operands apart: enum RCGOperand in rcg.c.inc.
OPERANDS = ("none", "r", "i", *MEMORY)

# The states that the condition codes can be in when the translator knows.
CC_OPS = ("flags", "addb", "addw", "addl", "subb", "subw", "subl",
          "cmpb", "cmpw", "cmpl", "logic")
# The conditions with an odd number; that before each is its inverse.
CONDITIONS = {"ls": 3, "cs": 5, "eq": 7, "vs": 9, "mi": 11, "lt": 13,
              "le": 15}

# Scratch that no access to memory needs.
T2 = "x13"


class Gadget(rcg.Gadget):
    """ A gadget with what write() needs to know of it:

    body    a function that writes it with a Body
    file    which C file it goes to
    keeps   whether it may leave what it writes as it was
    raises  whether it may raise an exception other than for an access """

    body = None
    file = "m68k_int"
    keeps = False
    raises = False

    def __init__(self, name, words, body, file=None, keeps=False,
                 raises=False, **kw):
        super().__init__(name, words, **kw)
        self.body = body
        self.file = file or ("m68k_mem" if self.accesses_memory else
                             "m68k_int")
        self.keeps = keeps
        self.raises = raises


class Body(rcg.Body):
    """ What the gadgets have in common. A register of the guest has 32 bits,
    and so has an address: all is computed in w registers. """

    helper_prefix = "target_m68k_helper_"

    def __init__(self, *args):
        super().__init__(*args)
        # The words and state that it writes, and those of which it writes
        # only a part.
        self.writes = set()
        self.partial = set()

    def get(self, dest, word, bits=32, signed=True):
        """ dest = the low bits of a register or flag, extended to 32. """
        if bits == 32:
            self.read_env(dest, word, 32)
            return
        at = word if word.startswith("%[") else self.word(word)
        op = ("ldrs" if signed else "ldr") + {8: "b", 16: "h"}[bits]
        self.emit(f"{op} {w(dest)}, [{self.env}, {at}]")
        self.define(dest)
        self.reads.add(word)

    def put(self, value, word, bits=32):
        """ The low bits of a register, or a flag, = value. """
        self.write_env(value, word, bits)
        self.writes.add(word)
        if bits < 32:
            self.partial.add(word)

    def get_pair(self, a, b, first, second):
        """ Two flags that are next to each other in env. """
        self.emit(f"ldp {w(a)}, {w(b)}, [{self.env}, %[{first}]]")
        self.define(a, b)
        self.reads.update((f"%[{first}]", f"%[{second}]"))

    def put_pair(self, a, b, first, second):
        self.emit(f"stp {w(a)}, {w(b)}, [{self.env}, %[{first}]]")
        self.writes.update((f"%[{first}]", f"%[{second}]"))

    def put_const(self, value, word):
        """ A register or flag = a constant, clobbering T2. """
        if value == 0:
            self.put("wzr", word)
        else:
            self.emit(f"mov {w(T2)}, {value}")
            self.put(T2, word)

    def alu(self, op, dest, *args):
        self.emit(f"{op} " + ", ".join(w(x) if re.fullmatch(r"x\d+", x) else x
                                       for x in (dest, *args)))

    def sign_extend(self, dest, value, bits):
        if bits < 32:
            self.emit(f"sxt{'b' if bits == 8 else 'h'} {w(dest)}, {w(value)}")
        elif dest != value:
            self.alu("mov", dest, value)

    def logic(self, value, bits):
        """ The flags of a move or logic operation: CC_OP_LOGIC. value must be
        sign-extended, or is so here with bits. Clobbers it. """
        self.sign_extend(value, value, bits)
        self.put(value, "%[n]")

    # Operands

    def address(self, kind, bits, second=False):
        """ The address of an operand in memory, in ADDR or for the second
        one of an instruction in B. """
        dest, n = (B, "2") if second else (ADDR, "")
        self.get(dest, "base" + n)
        if kind == "m":
            self.alu("sub", dest, dest, self.step(bits, n))
        if kind[0] == "x":
            self.get(T, "idx" + n, 16 if kind == "xw" else 32)
            self.alu("lsl", T, T, self.word("sh" + n))
            self.alu("add", dest, dest, T)
        if kind[0] in "dx":
            self.alu("add", dest, dest, self.word("disp" + n))
        return dest

    def step(self, bits, n=""):
        """ How far an access moves the address register: its size, but for
        A7 that is even, so the translator says it for a byte. """
        return self.word("step" + n) if bits == 8 else f"#{bits // 8}"

    def write_back(self, kind, bits, second=False):
        """ Once nothing can fault any more, the address register. """
        reg, n = (B, "2") if second else (ADDR, "")
        if kind == "p":
            self.alu("add", reg, reg, self.step(bits, n))
        if kind in ("p", "m"):
            self.put(reg, "base" + n)

    def fence(self):
        """ Every access of the guest is after all those before it, as TCG
        has it with a barrier op before each. In the gadget that costs next to
        nothing, so rcg.c.inc has none emitted. """
        self.emit("dmb ish")

    def fetch(self, dest, addr, bits, signed=True):
        self.fence()
        self.load(dest, addr, bits, signed=signed and bits < 32,
                  bswap=bits > 8)

    def write(self, value, addr, bits):
        self.fence()
        self.store(value, addr, bits, bswap=bits > 8)

    def modify(self, body):
        """ For an instruction that loads and then stores the same bytes:
        body(fetch, write) writes it with those two, which take a register
        and the number of bits. The way through has one lookup for both.
        Where that misses, each access does its own. """
        slow = "90"
        tmp, out, _ = rcg.tcti_memory.TMP
        body(lambda dest, bits, signed=True:
             self.fetch(dest, ADDR, bits, signed),
             lambda value, bits: self.write(value, ADDR, bits))
        self.set_aside(slow)

        def fetch(dest, bits, signed=True):
            self.fence()
            self.emit(*rcg.tcti_memory.create_tlb_fastpath(
                is_write=True, size=bits // 8, addr=ADDR,
                miss_label=slow, env=self.env, tlb=self.word("tlb"),
                cmp_operand="tlb_cmp_write", also=("tlb_cmp_read", T2)))
            load = {8: "ldrsb" if signed else "ldrb", 16: "ldrh",
                    32: "ldr"}[bits]
            self.emit(f"{load} {w(dest)}, [{ADDR}, {out}]")
            if bits == 16:
                self.emit(f"rev16 {w(dest)}, {w(dest)}")
                if signed:
                    self.sign_extend(dest, dest, 16)
            elif bits == 32:
                self.alu("rev", dest, dest)
            self.define(dest)

        def write(value, bits):
            self.fence()
            if bits == 8:
                self.emit(f"strb {w(value)}, [{ADDR}, {out}]")
                return
            swap, store = {16: ("rev16", "strh"), 32: ("rev", "str")}[bits]
            self.emit(f"{swap} {w(tmp)}, {w(value)}",
                      f"{store} {w(tmp)}, [{ADDR}, {out}]")

        body(fetch, write)

    def source(self, kind, bits, signed=True):
        """ The register that has the operand, sign-extended: A, or for an
        immediate its word. """
        if kind == "i":
            return self.word("imm")
        if kind == "r":
            self.get(A, "s", bits, signed)
        else:
            self.fetch(A, self.address(kind, bits), bits, signed)
        return A


def operand_words(kind, bits, second=False, reg="s"):
    n = "2" if second else ""
    if kind == "r":
        return [reg]
    if kind == "i":
        return ["imm"]
    if kind == "d":
        return ["base" + n, "disp" + n]
    if kind in "pm":
        return ["base" + n] + (["step" + n] if bits == 8 else [])
    return ["base" + n, "idx" + n, "sh" + n, "disp" + n]


def access(*kinds):
    """ The words of an access to memory, if one of the operands is there.
    Such a gadget needs loads or stores too. """
    return ["oi", "tlb"] if any(kind in MEMORY for kind in kinds) else []


# Moves

def move(src, dst, bits):
    def body(g):
        value = g.source(src, bits)
        if dst == "r":
            g.write_back(src, bits)
            g.put(value, "d", bits)
        else:
            g.write(value, g.address(dst, bits, True), bits)
            g.write_back(src, bits)
            g.write_back(dst, bits, True)
        g.put(value, "%[n]")
    return body


def movea(src, bits):
    """ All of a register = the sign-extended operand, and no flags. """
    def body(g):
        value = g.source(src, bits)
        g.write_back(src, bits)
        g.put(value, "d")
    return body


def lea(kind):
    def body(g):
        g.put(g.address(kind, 32), "d")
    return body


def exg(g):
    g.get(A, "d")
    g.get(B, "d2")
    g.put(B, "d")
    g.put(A, "d2")


# Arithmetic and logic

def arith(op, dst, src, bits):
    """ dst = dst op src, or for CMP only the flags. """
    logic = {"and": "and", "or": "orr", "eor": "eor"}.get(op)

    def operate(g, left, value):
        """ R = the result, T2 = the carry """
        if logic:
            g.alu(logic, R, left, value)
        else:
            g.alu(op + "s", R, left, value)
            g.emit(f"cset {w(T2)}, {'cs' if op == 'add' else 'cc'}")
            # A slow path of the store has to keep it.
            g.define(T2)
        g.define(R)

    def finish(g, value):
        """ The flags """
        g.sign_extend(R, R, bits)
        if logic:
            g.put(R, "%[n]")
        else:
            g.put_pair(T2, R, "x", "n")
            g.put(value, "%[v]")

    def from_other(g):
        """ The operand that is not dst in memory """
        if src == "i":
            return g.word("imm")
        g.get(B, "s", bits)
        return B

    def compare(g):
        if dst == "r":
            value = g.source(src, bits)
            g.get(R, "d", bits)
            g.write_back(src, bits)
            g.put_pair(R, value, "n", "v")
        else:
            g.fetch(A, g.address(dst, bits), bits)
            g.write_back(dst, bits)
            g.put_pair(A, from_other(g), "n", "v")

    def to_register(g):
        value = g.source(src, bits)
        g.get(B, "d", bits)
        operate(g, B, value)
        g.write_back(src, bits)
        g.put(R, "d", bits)
        finish(g, value)

    def to_memory(g):
        def body(fetch, write):
            g.address(dst, bits)
            fetch(A, bits)
            value = from_other(g)
            operate(g, A, value)
            write(R, bits)
            g.write_back(dst, bits)
            finish(g, value)
        g.modify(body)

    return compare if op == "cmp" else \
        to_register if dst == "r" else to_memory


def adda(op, src, bits):
    def body(g):
        value = g.source(src, bits)
        g.get(R, "d")
        g.alu(op, R, R, value)
        g.write_back(src, bits)
        g.put(R, "d")
    return body


def cmpa(src):
    """ CMPA.W: compares all of the register with the extended word. """
    def body(g):
        value = g.source(src, 16)
        g.get(R, "d")
        g.write_back(src, 16)
        g.put_pair(R, value, "n", "v")
    return body


def cmpm(bits):
    def body(g):
        g.fetch(A, g.address("p", bits), bits)
        g.address("p", bits, True)
        g.fetch(R, B, bits)
        g.write_back("p", bits)
        g.write_back("p", bits, True)
        g.put_pair(R, A, "n", "v")
    return body


def tst(src, bits):
    def body(g):
        value = g.source(src, bits)
        g.write_back(src, bits)
        g.put(value, "%[n]")
    return body


def neg(bits):
    def body(g):
        g.get(A, "d", bits)
        g.emit(f"negs {w(R)}, {w(A)}", f"cset {w(T)}, ne")
        g.put(R, "d", bits)
        g.sign_extend(R, R, bits)
        g.put_pair(T, R, "x", "n")
        g.put(A, "%[v]")
    return body


def invert(bits):
    def body(g):
        g.get(A, "d", bits)
        g.alu("mvn", R, A)
        g.put(R, "d", bits)
        g.put(R, "%[n]")
    return body


def extend(bits, to):
    def body(g):
        g.get(A, "d", bits)
        g.put(A, "d", to)
        g.put(A, "%[n]")
    return body


def swap(g):
    g.get(A, "d")
    g.alu("ror", A, A, "#16")
    g.put(A, "d")
    g.put(A, "%[n]")


def with_x(op):
    """ ADDX.L, SUBX.L and NEGX.L of registers, from and to CC_OP_FLAGS. """
    def body(g):
        g.get(T, "%[x]")
        g.get(A, "s")
        if op == "neg":
            g.alu("mov", B, "wzr")
        else:
            g.get(B, "d")
        if op == "add":
            g.emit(f"cmp {w(T)}, #1")
            g.alu("adcs", R, B, A)
        else:
            g.emit(f"cmp wzr, {w(T)}")
            g.alu("sbcs", R, B, A)
        g.emit(f"cset {w(T)}, {'cs' if op == 'add' else 'cc'}",
               f"csetm {w(T2)}, vs")
        g.get(A, "%[z]")
        g.alu("orr", A, A, R)
        g.put(R, "s" if op == "neg" else "d")
        g.put_pair(T, R, "x", "n")
        g.put_pair(T2, T, "v", "c")
        g.put(A, "%[z]")
    return body


def multiply_word(src, signed):
    def body(g):
        value = g.source(src, 16, signed)
        g.get(R, "d", 16, signed)
        g.alu("mul", R, R, value)
        g.write_back(src, 16)
        g.put(R, "d")
        g.put(R, "%[n]")
    return body


def multiply_long(src, signed):
    def body(g):
        value = g.source(src, 32)
        g.get(R, "d")
        if signed:
            g.emit(f"smull {R}, {w(R)}, {w(value)}",
                   f"cmp {R}, {w(R)}, sxtw")
        else:
            g.emit(f"umull {R}, {w(R)}, {w(value)}",
                   f"cmp {R}, {w(R)}, uxtw")
        g.emit(f"csetm {w(T)}, ne")
        g.write_back(src, 32)
        g.put(R, "d")
        flags_result(g, R, T, "wzr")
    return body


def flags_result(g, value, v, c):
    """ N, Z, V and C in CC_OP_FLAGS. """
    g.put_pair(value, v, "n", "v")
    g.put_pair(c, value, "c", "z")


def divide_long(signed):
    """ DIVU.L and DIVS.L of 32 by 32 bits: the quotient goes to d after the
    remainder went to d2. A division by 0 is the helper's. """
    def body(g):
        slow, join = g._labels()
        g.get(A, "s")
        g.get(B, "d")
        g.emit(f"cbz {w(A)}, {slow}f")
        g.alu("sdiv" if signed else "udiv", R, B, A)
        g.alu("msub", T, R, A, B)
        g.put(T, "d2")
        g.put(R, "d")
        flags_result(g, R, "wzr", "wzr")
        g.emit(f"{join}:")
        g.call_helper(slow, join, "divsl" if signed else "divul",
                      [f"lsr w1, {w(g.word('d'))}, #2",
                       f"lsr w2, {w(g.word('d2'))}, #2", "mov w3, wzr",
                       f"mov w4, {w(g.word('ilen'))}"], raises=True)
    return body


# Shifts. All leave the flags in CC_OP_FLAGS.

def shift(kind, bits, count):
    """ kind is that of the instruction, count "i" or "r". """
    left = kind[2] == "l"
    arithmetic = kind[:2] == "as"

    def body(g):
        # Of a register, the count is modulo 64. If it is 0, C is clear and X
        # stays. A 64-bit shift has the last bit that was shifted out.
        g.get(A, "d", bits, arithmetic)
        if count == "i":
            n = g.word("imm")
        else:
            n = B
            g.get(B, "s")
            g.emit(f"ands {w(B)}, {w(B)}, #63")
        v = "wzr"
        if left:
            g.emit(f"lsl {R}, {A}, {n}")
            if arithmetic:
                # V is set if the sign changed at any time. The register has
                # the extended value, of which the shift must keep every bit:
                # with 32 it does, and that is as good as any more.
                m = n
                if count == "r":
                    m = T2
                    g.emit(f"mov {w(T2)}, #32", f"cmp {w(B)}, {w(T2)}",
                           f"csel {w(T2)}, {w(B)}, {w(T2)}, lo")
                g.emit(f"sxtw {T}, {w(A)}", f"lsl {T}, {T}, {m}",
                       f"cmp {T}, {w(T)}, "
                       f"{ {8: 'sxtb', 16: 'sxth', 32: 'sxtw'}[bits] }",
                       f"csetm {w(T2)}, ne")
                v = T2
                if count == "r":
                    g.emit(f"cmp {w(B)}, #0")
            g.emit(f"ubfx {T}, {R}, #{bits}, #1")
            if arithmetic and count == "r":
                g.alu("csel", T, T, "wzr", "ne")
        else:
            g.emit(f"lsl {R}, {A}, #32",
                   f"{'asr' if arithmetic else 'lsr'} {R}, {R}, {n}",
                   f"ubfx {T}, {R}, #31, #1", f"lsr {R}, {R}, #32")
        g.put(R, "d", bits)
        g.sign_extend(R, R, bits)
        if count == "i":
            g.put_pair(T, R, "x", "n")
        else:
            g.get(A, "%[x]")
            g.alu("csel", A, T, A, "ne")
            g.put_pair(A, R, "x", "n")
        g.put(v, "%[v]")
        g.put_pair(T, R, "c", "z")
    return body


def rotate(left, bits, count):
    """ ROL and ROR: X stays. """
    def body(g):
        g.get(A, "d", bits, False)
        if bits == 8:
            g.emit(f"mov {w(T)}, #0x01010101")
            g.alu("mul", A, A, T)
        elif bits == 16:
            g.emit(f"bfi {w(A)}, {w(A)}, #16, #16")
        if count == "i":
            n = g.word("imm")
        else:
            n = B
            g.get(B, "s")
        if left:
            g.alu("neg", T, n)
            g.alu("ror", R, A, T)
        else:
            g.alu("ror", R, A, n)
        g.put(R, "d", bits)
        g.sign_extend(R, R, bits)
        g.alu("and" if left else "lsr", T, R, "#1" if left else "#31")
        if count == "r":
            g.emit(f"tst {w(B)}, #63")
            g.alu("csel", T, "wzr", T, "eq")
        flags_result(g, R, "wzr", T)
    return body


# Bits

def bit(op, num, dst):
    """ BTST, BCHG, BCLR and BSET of a long in a register or a byte in memory.
    They change Z alone, in CC_OP_FLAGS. """
    bits = 32 if dst == "r" else 8

    def number(g):
        if num == "i":
            return g.word("bit")
        g.get(B, "s")
        if bits == 8:
            g.alu("and", B, B, "#7")
        return B

    def operate(g):
        """ T = the bit, R = the result """
        n = number(g)
        g.emit(f"mov {w(T)}, #1")
        g.alu("lsl", T, T, n)
        g.define(T)
        if op != "btst":
            insn = {"bchg": "eor", "bclr": "bic", "bset": "orr"}[op]
            g.alu(insn, R, A, T)

    def finish(g):
        g.alu("and", T, A, T)
        g.put(T, "%[z]")

    def of_register(g):
        g.get(A, "d")
        operate(g)
        if op != "btst":
            g.put(R, "d")
        finish(g)

    def test(g):
        g.fetch(A, g.address(dst, 8), 8, False)
        operate(g)
        g.write_back(dst, 8)
        finish(g)

    def change(g):
        def body(fetch, write):
            g.address(dst, 8)
            fetch(A, 8, False)
            operate(g)
            write(R, 8)
            g.write_back(dst, 8)
            finish(g)
        g.modify(body)

    return of_register if dst == "r" else test if op == "btst" else change


# Condition codes

def arm_condition(g, state, cond):
    """ Sets the host's flags for the guest's condition, one of CONDITIONS, in
    a CC_OP state, and returns the host's condition that then holds for it.
    None if the condition is constant. """
    size = {"b": 24, "w": 16, "l": 0}.get(state[-1])
    kind = state[:-1]
    if state == "logic":
        if cond in ("cs", "vs"):
            return None
        g.get(A, "%[n]")
        g.emit(f"cmp {w(A)}, #0")
        return {"ls": "eq", "eq": "eq", "mi": "mi", "lt": "mi",
                "le": "le"}[cond]
    if state == "flags":
        if cond in ("cs", "eq", "vs", "mi"):
            g.get(A, {"cs": "%[c]", "eq": "%[z]", "vs": "%[v]",
                      "mi": "%[n]"}[cond])
            g.emit(f"cmp {w(A)}, #0")
            return {"cs": "ne", "eq": "eq"}.get(cond, "mi")
        if cond == "ls":
            g.get_pair(A, B, "c", "z")
            g.emit(f"cmp {w(A)}, #0", f"ccmp {w(B)}, #0, #4, eq")
            return "eq"
        g.get_pair(A, B, "n", "v")
        g.alu("eor", A, A, B)
        if cond == "lt":
            g.emit(f"cmp {w(A)}, #0")
            return "mi"
        g.get(B, "%[z]")
        # N if Z is set
        g.emit(f"cmp {w(B)}, #0", f"ccmp {w(A)}, #0, #8, ne")
        return "mi"
    if kind == "cmp":
        g.get_pair(A, B, "n", "v")
        if cond in ("vs", "mi") and size:
            g.alu("lsl", A, A, f"#{size}")
            g.alu("cmp", A, B, f"lsl #{size}")
        else:
            g.alu("cmp", A, B)
        return {"ls": "ls", "cs": "lo"}.get(cond, cond)
    if cond == "cs":
        g.get(A, "%[x]")
        g.emit(f"cmp {w(A)}, #0")
        return "ne"
    if cond in ("eq", "mi"):
        g.get(A, "%[n]")
        g.emit(f"cmp {w(A)}, #0")
        return cond
    if cond == "ls":
        g.get_pair(A, B, "x", "n")
        g.emit(f"cmp {w(A)}, #0", f"ccmp {w(B)}, #0, #4, eq")
        return "eq"
    # The operation again, at the top of the register: CC_N has the result
    # and CC_V the second operand.
    g.get_pair(A, B, "n", "v")
    g.alu("sub" if kind == "add" else "add", A, A, B)
    if size:
        g.alu("lsl", A, A, f"#{size}")
    g.alu("cmn" if kind == "add" else "cmp", A, B, f"lsl #{size}")
    return cond


def branch(state, number):
    """ Goes to its label if the condition holds, and leaves CC_OP right for
    the TBs that follow. """
    cond = {n & ~1: c for c, n in CONDITIONS.items()}[number & ~1]

    def body(g):
        g.put_const(f"%[op_{state}]", "%[cc_op]")
        arm = arm_condition(g, state, cond)
        g.branch(arm if number & 1 else rcg.ARM_INVERT[arm])
    return body


def set_byte(state, number):
    """ Scc of a register """
    cond = {n & ~1: c for c, n in CONDITIONS.items()}[number & ~1]

    def body(g):
        arm = arm_condition(g, state, cond)
        g.emit(f"csetm {w(R)}, {arm if number & 1 else rcg.ARM_INVERT[arm]}")
        g.put(R, "d", 8)
    return body


def dbf(g):
    """ DBF, which goes to its label once the counter has run out. """
    if "ccop" in g.spec.words:
        g.put(g.word("ccop"), "%[cc_op]")
    g.get(A, "d", 16, False)
    g.alu("sub", R, A, "#1")
    g.put(R, "d", 16)
    g.emit(f"cmp {w(A)}, #0")
    g.branch("eq")


def set_cc_op(g):
    g.put(g.word("ccop"), "%[cc_op]")


def compute_flags(g, state):
    """ CC_OP_FLAGS from another state; as gen_flush_flags(). """
    size = {"b": 24, "w": 16, "l": 0}.get(state[-1])
    kind = state[:-1]
    if state == "logic":
        g.get(A, "%[n]")
        g.put("wzr", "%[v]")
        g.put_pair("wzr", A, "c", "z")
        return
    g.get_pair(A, B, "n", "v")
    if kind == "cmp":
        g.alu("lsl", T, A, f"#{size}")
        g.alu("subs", R, T, B, f"lsl #{size}")
        g.emit(f"cset {w(T)}, cc", f"csetm {w(T2)}, vs")
        g.alu("asr", R, R, f"#{size}")
        flags_result(g, R, T2, T)
        return
    g.alu("sub" if kind == "add" else "add", T, A, B)
    g.alu("lsl", T, T, f"#{size}")
    g.alu("cmn" if kind == "add" else "cmp", T, B, f"lsl #{size}")
    g.emit(f"csetm {w(T2)}, vs")
    g.get(R, "%[x]")
    g.put(T2, "%[v]")
    g.put_pair(R, A, "c", "z")


def flush(state):
    return lambda g: compute_flags(g, state)


def flush_dynamic(g):
    """ The same from the state that CC_OP says. """
    labels = {}
    done = g._labels()[0]
    g.get(ADDR, "%[cc_op]")
    states = [s for s in CC_OPS if s != "flags"]
    # The most frequent first
    states.sort(key=lambda s: ("logic", "cmpl", "subl").index(s)
                if s in ("logic", "cmpl", "subl") else 3)
    g.emit(f"cmp {w(ADDR)}, %[op_flags]", f"b.eq {done}f")
    for state in states[:-1]:
        labels[state] = g._labels()[0]
        g.emit(f"cmp {w(ADDR)}, %[op_{state}]", f"b.eq {labels[state]}f")
    for state in reversed(states):
        if state in labels:
            g.emit(f"{labels[state]}:")
        compute_flags(g, state)
        if state != states[0]:
            g.emit(f"b {done}f")
    g.emit(f"{done}:")
    g.put_const("%[op_flags]", "%[cc_op]")


# The stack and jumps

def push(g, value):
    """ Pushes a register, from which on nothing can fault, and returns the
    register that has the new A7. """
    g.get(B, "%[a7]")
    g.alu("sub", B, B, "#4")
    g.write(value, B, 32)
    return B


def pea(kind):
    def body(g):
        value = g.word("imm") if kind == "i" else g.address(kind, 32)
        g.put(push(g, value), "%[a7]")
    return body


def leave_tb(g):
    """ What comes with a write to the pc: CC_OP, if the word is there. """
    if "ccop" in g.spec.words:
        g.put(g.word("ccop"), "%[cc_op]")


def jsr(g):
    addr = g.address("d", 32)
    g.put(push(g, g.word("imm")), "%[a7]")
    leave_tb(g)
    g.put(addr, "%[pc]")


def jmp_indirect(g):
    """ JMP ([d]) """
    g.fetch(A, g.address("d", 32), 32)
    leave_tb(g)
    g.put(A, "%[pc]")


def rts(g):
    g.get(ADDR, "%[a7]")
    g.fetch(A, ADDR, 32)
    g.alu("add", ADDR, ADDR, "#4")
    g.put(ADDR, "%[a7]")
    leave_tb(g)
    g.put(A, "%[pc]")


def link(g):
    g.get(A, "d")
    sp = push(g, A)
    g.put(sp, "d")
    g.alu("add", sp, sp, g.word("disp"))
    g.put(sp, "%[a7]")


def unlk(g):
    g.get(ADDR, "d")
    g.fetch(A, ADDR, 32)
    g.alu("add", ADDR, ADDR, "#4")
    g.put(A, "d")
    g.put(ADDR, "%[a7]")


def look_up(g):
    g.get(ADDR, "%[pc]")
    g.lookup_tb(ADDR, "%[hflags]")


def movem(store, kind, count):
    """ MOVEM.L of count registers, whose numbers are four bits each of the
    word list, that for the lowest address first. It makes one access for all
    of them, the parts of which have no order among themselves. What it cannot
    do so, the helper does one by one. """
    size = 4 * count

    def body(g):
        slow, join = g._labels()
        regs = g.word("list")
        g.get(ADDR, "base")
        if kind == "d":
            g.alu("add", ADDR, ADDR, g.word("disp"))
        elif kind == "m":
            g.alu("sub", ADDR, ADDR, f"#{size}")
        g.fence()
        g.emit(*rcg.tcti_memory.create_tlb_fastpath(
            is_write=store, size=size, addr=ADDR, miss_label=slow, env=g.env,
            tlb=g.word("tlb"),
            cmp_operand="tlb_cmp_write" if store else "tlb_cmp_read"),
               f"add {T}, {rcg.OUT}, {ADDR}")
        for i in range(0, count, 2):
            pair = [A, B][:count - i]
            at = f"[{T}, #{4 * i}]"
            numbers = [f"ubfx {x}, {regs}, #{4 * (i + j)}, #4"
                       for j, x in enumerate((R, T2)[:len(pair)])]
            swaps = [f"rev {w(x)}, {w(x)}" for x in pair]
            many = "p" if len(pair) == 2 else "r"
            host = ", ".join(w(x) for x in pair)
            env = [f"{'ldr' if store else 'str'} {w(x)}, "
                   f"[{g.env}, {n}, lsl #2]"
                   for x, n in zip(pair, (R, T2))]
            g.emit(*numbers)
            if store:
                g.emit(*env, *swaps, f"st{many} {host}, {at}")
            else:
                g.emit(f"ld{many} {host}, {at}", *swaps, *env)
        g.emit(f"{join}:")
        g.define(ADDR)
        g.call_helper(slow, join, "movem_store" if store else "movem_load",
                      [f"mov w1, {w(T2)}", f"mov x2, {regs}",
                       f"mov w3, #{count}",
                       *(["orr w3, w3, %[movem_down]"] if kind == "m" else
                         [])],
                      store=[f"mov {w(T2)}, {w(ADDR)}"],
                      keep=[ADDR, *([] if kind == "d" else
                                    [g.word("base")])], raises=True)
        if kind == "p":
            g.alu("add", ADDR, ADDR, f"#{size}")
        if kind != "d":
            g.put(ADDR, "base")
    return body


# The cases of tests/tcg/m68k/system: the text of a few instructions, and what
# is in the registers (enum rcg_kind there). %d1 to %d3 and %a2 and %a3 have
# values. %d4 and %d5 are small indexes, %a0 and %sp, and %a1 and %a6, are
# close to the end of a page, two different ones.

FIRST = {"d": ("(%a0)", "4(%a0)", "-6(%a0)"), "p": ("(%a0)+",),
         "m": ("-(%a0)",),
         "xw": ("2(%a0,%d4.w)", "-4(%a0,%d5.w*4)"),
         "xl": ("(%a0,%d4.l*2)", "(0x120,%a0,%d5.l*8)")}
SECOND = {"d": ("(%a1)", "-2(%a1)"), "p": ("(%a1)+",), "m": ("-(%a1)",),
          "xw": ("(%a1,%d5.w*2)",), "xl": ("-8(%a1,%d4.l*8)",)}
IMMEDIATES = {"b": (0x12, -1), "w": (0x1234, -0x8000),
              "l": (0x12345678, -0x8000)}
CONDITION_NAMES = ("hi", "ls", "cc", "cs", "ne", "eq", "vc", "vs", "pl", "mi",
                   "ge", "lt", "gt", "le")


def register_cases():
    for z in SIZES:
        for op in ("add", "sub", "and", "or", "cmp", "eor"):
            yield f"{op}.{z} %d2,%d1"
            yield f"{op}.{z} %d1,%d1"
            for imm in IMMEDIATES[z]:
                yield f"{op}i.{z} #{imm},%d1"
        for op in ("addq", "subq"):
            yield f"{op}.{z} #1,%d1"
            yield f"{op}.{z} #8,%d1"
        yield f"move.{z} %d2,%d1"
        yield f"move.{z} #{IMMEDIATES[z][0]},%d1"
        for op in ("clr", "neg", "not", "tst", "negx"):
            yield f"{op}.{z} %d1"
        for op in ("addx", "subx"):
            yield f"{op}.{z} %d2,%d1"
            yield f"{op}.{z} %d1,%d1"
        for op in ("asl", "asr", "lsl", "lsr", "rol", "ror", "roxl", "roxr"):
            for count in ("#1", "#3", "#7", "#8", "%d2", "%d1"):
                yield f"{op}.{z} {count},%d1"
            for count in (8, 16, 31, 32, 33, 40, 64):
                yield f"moveq #{count},%d2; {op}.{z} %d2,%d1"
    for z in "wl":
        for op in ("add", "sub", "cmp"):
            yield f"{op}a.{z} %d2,%a2"
            yield f"{op}a.{z} %a3,%a2"
            yield f"{op}a.{z} #{IMMEDIATES[z][1]},%a2"
            yield f"{op}.{z} %a2,%d1"
        yield f"addq.{z} #3,%a2"
        yield f"subq.{z} #8,%a2"
        yield f"move.{z} %a2,%d1"
        yield f"movea.{z} %d2,%a2"
        yield f"movea.{z} #-0x1234,%a2"
        yield f"tst.{z} %a2"
        for op in ("mulu", "muls"):
            yield f"{op}.{z} %d2,%d1"
            yield f"{op}.{z} %d1,%d1"
            yield f"{op}.{z} #-0x1234,%d1"
    for op in ("divu", "divs"):
        yield f"{op}.l %d2,%d1"
        yield f"{op}l.l %d2,%d3:%d1"
        yield f"{op}l.l %d1,%d2:%d1"
    yield from ("mulu.l %d2,%d3:%d1", "muls.l %d2,%d3:%d1", "moveq #0,%d1",
                "moveq #-7,%d1", "ext.w %d1", "ext.l %d1", "extb.l %d1",
                "swap %d1", "exg %d1,%d2", "exg %d1,%a2", "exg %a2,%a3",
                "st %d1", "sf %d1", "move %ccr,%d1", "move %d2,%ccr")
    for op in ("btst", "bchg", "bclr", "bset"):
        for num in ("#0", "#7", "#31", "%d2", "%d1"):
            yield f"{op} {num},%d1"
    for ea in ("(%a2)", "0x1234(%a2)", "-4(%a2,%d2.w)", "(%a2,%d2.l*4)",
               "(0x12345678,%a2,%d2.l*8)", "(-0x4000,%a2,%d2.w*2)",
               "0x1234.w", "-0x1234.w", "0x12345678.l", ".(%pc)",
               ".(%pc,%d2.w)"):
        yield f"lea {ea},%a3"
    # Base and index left out: (0x1234,%d2.l*4) and (-0x1234.w,%a2)
    yield ".short 0x47f2, 0x2da0, 0x1234"
    yield ".short 0x47f2, 0x0160, 0xedcc"
    # The base left out of what is relative to the pc, which then is none
    yield ".short 0x47fb, 0x2db0, 0x1234, 0x5678"


def setters():
    """ An instruction for each state of CC_OP """
    for z in SIZES:
        for op in ("add", "sub", "cmp"):
            yield f"{op}.{z} %d2,%d1"
            # Again, as it must not be where a page of code and its TB end
            yield f"{op}.{z} %d3,%d1"
    yield "and.w %d2,%d1"
    yield "asl.w %d2,%d1"


def branch_cases():
    for setter in setters():
        for cond in CONDITION_NAMES:
            yield f"{setter}; s{cond} %d3"
            yield f"{setter}; b{cond} 1f; moveq #1,%d3; 1:"
            # With a new TB, the translator does not know CC_OP.
            yield f"{setter}; bra.w 1f; 1: b{cond} 1f; moveq #1,%d3; 1:"
        yield f"{setter}; bset #3,%d3"
        yield f"{setter}; bra.w 1f; 1: s{cond} %d3"
        yield f"{setter}; dbra %d1,1f; moveq #1,%d3; 1:"
        yield f"{setter}; dbne %d1,1f; moveq #1,%d3; 1:"
    yield "dbra %d1,1f; moveq #1,%d3; 1:"


def memory_cases():
    first = [ea for eas in FIRST.values() for ea in eas]
    second = [ea for eas in SECOND.values() for ea in eas]
    for z in SIZES:
        for src in ("%d1", f"#{IMMEDIATES[z][0]}", *first):
            for dst in ("%d2", *second):
                if "(" in src + dst:
                    yield f"move.{z} {src},{dst}"
        for ea in first:
            for op in ("add", "sub", "and", "or", "cmp"):
                yield f"{op}.{z} {ea},%d1"
            for op in ("add", "sub", "and", "or", "eor"):
                yield f"{op}.{z} %d1,{ea}"
                yield f"{op}i.{z} #{IMMEDIATES[z][0]},{ea}"
            yield f"cmpi.{z} #{IMMEDIATES[z][0]},{ea}"
            yield f"addq.{z} #1,{ea}"
            yield f"subq.{z} #8,{ea}"
            yield f"tst.{z} {ea}"
            yield f"clr.{z} {ea}"
            yield f"neg.{z} {ea}"
        yield f"cmpm.{z} (%a0)+,(%a1)+"
        yield f"cmpm.{z} (%a0)+,(%a0)+"
        yield f"addx.{z} -(%a0),-(%a1)"
        yield f"move.{z} (%a0)+,(%a0)+"
        yield f"move.{z} (%a0)+,(%a0)"
        yield f"move.{z} -(%a0),-(%a0)"
        yield f"move.{z} (%sp)+,-(%a1)"
        yield f"move.{z} -(%a1),-(%sp)"
        yield f"add.{z} %d1,-(%sp)"
        yield f"tst.{z} (%sp)+"
    for z in "wl":
        yield f"move.{z} %a0,-(%a0)"
        yield f"move.{z} %a0,(%a0)+"
        yield f"move.{z} (%a0)+,(%a1,%a0.l)"
        for op in ("move", "add", "sub", "cmp"):
            for ea in first:
                yield f"{op}a.{z} {ea},%a2"
            yield f"{op}a.{z} (%a0)+,%a0"
            yield f"{op}a.{z} (%a0),%a0"
        for op in ("mulu", "muls"):
            for ea in first:
                yield f"{op}.{z} {ea},%d1"
    for op in ("btst", "bchg", "bclr", "bset"):
        for ea in (*first, "(%sp)+"):
            yield f"{op} #5,{ea}"
            yield f"{op} %d1,{ea}"
        yield f"cmp.w %d2,%d1; {op} #5,(%a0)"
        yield f"cmp.w %d2,%d1; move %ccr,%d1; {op} #5,%d1"
    yield "lsr.w (%a0)+"
    yield "seq (%a0)"
    # Over the end of the address space, and what goes through memory
    yield "move.l (0x7ffffff0,%a0,%a3.l),%d1"
    yield "move.l ([%a0],4),%d1"
    # The stack
    yield "pea 0x1234.w"
    for ea in ("(%a2)", "8(%a2)", "(%a2,%d2.w)", "4(%a2,%d2.l*4)", "(%sp)"):
        yield f"pea {ea}"
    yield "bsr.w 1f; nop; 1:"
    yield "and.w %d2,%d1; bsr.w 1f; moveq #1,%d3; 1:"
    for flags in ("", "and.w %d2,%d1; "):
        yield f"lea 1f(%pc),%a2; {flags}jsr (%a2); moveq #1,%d3; 1:"
        yield f"lea 1f(%pc),%a2; {flags}jmp (%a2); moveq #1,%d3; 1:"
        yield f"pea 1f(%pc); {flags}rts; moveq #1,%d3; 1:"
    yield "bsr.w 1f; bra.s 2f; 1: moveq #1,%d3; rts; nop; 2:"
    yield "moveq #1,%d0; jmp 2(%pc,%d0.l*2); 1: moveq #1,%d3; moveq #2,%d2"
    yield "moveq #1,%d0; jsr 2(%pc,%d0.w*2); 1: moveq #1,%d3; moveq #2,%d2"
    yield "link.w %a2,#-16"
    yield "link.l %a2,#0x12340"
    yield "link.w %sp,#-16"
    yield "unlk %a6"
    yield "unlk %a0"
    yield "unlk %sp"
    regs = [f"%{x}{i}" for x in "da" for i in range(8)]
    for count in range(1, 17):
        some = regs[1:count + 1] if count < 16 else regs
        some = "/".join(some)
        few = "/".join((regs[1:8] + regs[10:15] + regs[:1])[:count])
        most = "/".join((regs[:8] + regs[9:])[-count:])
        for ea in ("(%a0)", "-32(%a0)"):
            yield f"movem.l {some},{ea}"
            yield f"movem.l {ea},{some}"
        if count < 16:
            yield f"movem.l {most},-(%a0)"
        yield f"movem.l {few},-(%sp)"
        yield f"movem.l (%a0)+,{some}"
        yield f"movem.l (%sp)+,{few}"
    yield "movem.l %d1/%a0,-(%a0)"
    yield "movem.w %d1/%a1,-(%a0)"
    yield "movem.w (%a0)+,%d1/%a1"
    yield "movem.l (%a0,%d4.w),%d1/%a1"


def undefined_cases():
    """ Divisions whose quotient may be too large, which then leave N as QEMU
    had it in env before, in whatever state the condition codes were """
    for op in ("divu", "divs"):
        yield f"{op}.w %d2,%d1"
        yield f"{op}.l %d2,%d3:%d1"


def system_cases():
    """ What TCG does alone, but what the translator could take for one that
    has an immediate operand, or that is no instruction """
    for op in ("ori", "andi", "eori"):
        yield f"{op} #0x15,%ccr"
        yield f"{op} #0x15,%sr"
    yield "move #0x15,%ccr"
    # LEA, PEA, JSR, JMP and MOVEM of an immediate, and CMPI to one
    for word in (0x47fc, 0x487c, 0x4ebc, 0x4efc, 0x0cbc):
        yield f".short {word:#x}"
    yield ".short 0x4cfc, 0x0006"


def jump_cases():
    """ What works only where it was assembled. The last three jump through
    memory as a PLT does: relative to the pc, with a displacement of 16 or 32
    bits, and with an absolute address. """
    for flags in ("", "and.w %d2,%d1; "):
        yield f"{flags}jsr 1f; nop; 1:"
        yield f"{flags}jmp 1f; nop; 1:"
        for word, size, base in ((0x161, "short", "-3b"), (0x171, "long", "-3b"),
                                 (0x1f1, "long", "")):
            yield (f"{flags}.short 0x4efb; 3: .short {word:#x}; "
                   f".{size} 2f{base}; 2: .long 1f; moveq #1,%d3; 1:")


def wild_cases():
    """ What may jump anywhere """
    yield "rtd #8"
    yield "rts"
    for ea in ("([%a0])", "([4,%a0])", "([%a0],4)", "([%a0,%d4.w*2])"):
        yield f"and.w %d2,%d1; jmp {ea}"
        yield f"jmp {ea}"
    yield "jsr ([%a0])"


def insn_cases():
    for text in (*register_cases(), *system_cases()):
        yield text, "REG"
    for text in undefined_cases():
        yield text, "ALONE"
    for text in branch_cases():
        yield text, "BRANCH"
    for text in memory_cases():
        yield text, "MEM"
    for text in jump_cases():
        yield text, "JUMP"
    for text in wild_cases():
        yield text, "WILD"


def write_insn_cases(out):
    rcg.write_cases(
        insn_cases(), out, "rcg_",
        lambda c, name: [f"extern const uint16_t {name}[], {name}_end[];",
                         f'asm("{name}: {c[0]}\\n"',
                         f'    "{name}_end: trap #0");'],
        lambda c, name: f'"{c[0]}", {name}, {name}_end, RCG_{c[1]}')


class M68K(rcg.Target):
    """ The gadgets. """

    files = ("m68k_int", "m68k_mem", "m68k_move", "m68k_stack")
    # Those that hold where env has a register
    registers = ("d", "d2", "s", "base", "idx", "base2", "idx2")
    narrow = (*registers, "imm", "disp", "disp2", "step", "step2", "sh",
              "sh2", "ccop", "ilen", "bit")
    word_names = (*narrow, "list", *rcg.LOOKUP_WORDS)
    operands = {
        **{name: f"offsetof(CPUM68KState, {field})"
           for name, field in STATE.items()},
        **{f"op_{state}": f"CC_OP_{state.upper()}" for state in CC_OPS},
        **rcg.LOOKUP_OPERANDS,
        "hflags": "offsetof(CPUM68KState, hflags)",
        "movem_down": "RCG_MOVEM_DOWN",
    }
    assumptions = (
        "offsetof(CPUM68KState, dregs) != 0",
        "offsetof(CPUM68KState, aregs) != 32",
        *(f"offsetof(CPUM68KState, cc_{b}) != "
          f"offsetof(CPUM68KState, cc_{a}) + 4"
          for a, b in ("xn", "nv", "vc", "cz")),
    )
    body_class = Body
    tests = {"insns": write_insn_cases}

    def __init__(self):
        super().__init__()
        self.harness = rcg.TctiHarness("goto_tb")
        self.specs = list(self.make())

    def gadgets(self):
        return self.specs

    def write(self, g):
        g.spec.body(g)

    def file(self, spec):
        return spec.file

    def make(self):
        # The first is in none of the tables, where 0 is for no gadget.
        yield Gadget("look_up_pc", rcg.LOOKUP_WORDS, look_up,
                     file="m68k_stack")
        yield from self.moves()
        yield from self.arithmetic()
        yield from self.shifts()
        yield from self.bits()
        yield from self.conditions()
        yield from self.stack()

    def moves(self):
        for name, bits in SIZES.items():
            for src in OPERANDS[1:]:
                for dst in ("r", *MEMORY):
                    if src[0] == dst[0] == "x":
                        # More words than a gadget can have
                        continue
                    yield Gadget(
                        f"move_{name}_{src}_{dst}",
                        operand_words(src, bits) +
                        operand_words(dst, bits, True, "d") +
                        access(src, dst), move(src, dst, bits),
                        file=None if dst == "r" else "m68k_move",
                        loads=src in MEMORY, stores=dst in MEMORY,
                        pure=src in "ri" and dst == "r")
        for name, bits in SIZES.items():
            for src in OPERANDS[1:]:
                if bits == 8 or src == "i" and bits == 16:
                    continue
                yield Gadget(f"movea_{name}_{src}",
                             [*operand_words(src, bits), "d", *access(src)],
                             movea(src, bits), loads=src in MEMORY,
                             pure=src in "ri")
        for kind in ("d", "xw", "xl"):
            yield Gadget(f"lea_{kind}", [*operand_words(kind, 32), "d"],
                         lea(kind), pure=True)
        yield Gadget("exg", ["d", "d2"], exg, pure=True)

    def arithmetic(self):
        for op in ("add", "sub", "cmp", "and", "or", "eor"):
            for name, bits in SIZES.items():
                for src in OPERANDS[1:]:
                    for dst in ("r", *MEMORY):
                        if src in MEMORY and (dst != "r" or op == "eor") or \
                                op == "cmp" and src == "r" and dst != "r":
                            # There is no such instruction.
                            continue
                        yield Gadget(
                            f"{op}_{name}_{src}_{dst}",
                            operand_words(src, bits) +
                            operand_words(dst, bits, False, "d") +
                            access(src, dst), arith(op, dst, src, bits),
                            loads=src in MEMORY or dst in MEMORY,
                            stores=dst in MEMORY and op != "cmp",
                            pure=src in "ri" and dst == "r")
        for op in ("add", "sub"):
            for name in "wl":
                bits = SIZES[name]
                for src in ("r", *MEMORY):
                    yield Gadget(f"{op}a_{name}_{src}",
                                 [*operand_words(src, bits), "d",
                                  *access(src)], adda(op, src, bits),
                                 loads=src != "r", pure=src == "r")
        for src in ("r", *MEMORY):
            yield Gadget(f"cmpa_w_{src}",
                         [*operand_words(src, 16), "d", *access(src)],
                         cmpa(src), loads=src != "r", pure=src == "r")
        for name, bits in SIZES.items():
            step = ["step", "step2"] if bits == 8 else []
            yield Gadget(f"cmpm_{name}", ["base", "base2", *step, "oi", "tlb"],
                         cmpm(bits), loads=True)
            for src in ("r", *MEMORY):
                yield Gadget(f"tst_{name}_{src}",
                             [*operand_words(src, bits), *access(src)],
                             tst(src, bits), loads=src != "r",
                             pure=src == "r")
            yield Gadget(f"neg_{name}", ["d"], neg(bits), pure=True)
            yield Gadget(f"not_{name}", ["d"], invert(bits), pure=True)
        yield Gadget("ext_w", ["d"], extend(8, 16), pure=True)
        yield Gadget("ext_l", ["d"], extend(16, 32), pure=True)
        yield Gadget("extb_l", ["d"], extend(8, 32), pure=True)
        yield Gadget("swap", ["d"], swap, pure=True)
        yield Gadget("addx_l", ["d", "s"], with_x("add"), pure=True)
        yield Gadget("subx_l", ["d", "s"], with_x("sub"), pure=True)
        yield Gadget("negx_l", ["s"], with_x("neg"), pure=True)
        for src in OPERANDS[1:]:
            for sign in "us":
                yield Gadget(f"mul{sign}_w_{src}",
                             [*operand_words(src, 16), "d", *access(src)],
                             multiply_word(src, sign == "s"),
                             loads=src in MEMORY, pure=src in "ri")
                yield Gadget(f"mul{sign}_l_{src}",
                             [*operand_words(src, 32), "d", *access(src)],
                             multiply_long(src, sign == "s"),
                             loads=src in MEMORY, pure=src in "ri")
        for sign in "us":
            yield Gadget(f"div{sign}_l", ["d", "d2", "s", "ilen"],
                         divide_long(sign == "s"), raises=True)

    def shifts(self):
        for name, bits in SIZES.items():
            for count in "ir":
                words = ["d", "imm" if count == "i" else "s"]
                for kind in ("asr", "asl", "lsr", "lsl"):
                    yield Gadget(f"{kind}_{name}_{count}", words,
                                 shift(kind, bits, count), pure=True)
                for kind in ("ror", "rol"):
                    yield Gadget(f"{kind}_{name}_{count}", words,
                                 rotate(kind == "rol", bits, count),
                                 pure=True)

    def bits(self):
        for op in ("btst", "bchg", "bclr", "bset"):
            for num in "ir":
                for dst in ("r", *MEMORY):
                    yield Gadget(
                        f"{op}_{num}_{dst}",
                        ["bit" if num == "i" else "s",
                         *operand_words(dst, 8, False, "d"), *access(dst)],
                        bit(op, num, dst), loads=dst != "r",
                        stores=dst != "r" and op != "btst", pure=dst == "r")

    def conditions(self):
        for state in CC_OPS:
            for number in range(2, 16):
                if state == "logic" and number in (4, 5, 8, 9):
                    continue
                yield Gadget(f"b{number}_{state}", [], branch(state, number),
                             branches=True)
                yield Gadget(f"s{number}_{state}", ["d"],
                             set_byte(state, number), pure=True)
            if state != "flags":
                yield Gadget(f"flush_{state}", [], flush(state), pure=True)
        yield Gadget("flush_dynamic", [], flush_dynamic, keeps=True)
        yield Gadget("dbf", ["d"], dbf, branches=True)
        yield Gadget("dbf_cc", ["d", "ccop"], dbf, branches=True)
        yield Gadget("set_cc_op", ["ccop"], set_cc_op, pure=True)

    def stack(self):
        mem = ["oi", "tlb"]
        for kind in ("i", "d", "xw", "xl"):
            yield Gadget(f"pea_{kind}", [*operand_words(kind, 32), *mem],
                         pea(kind), stores=True, file="m68k_stack")
        for cc, extra in ("", []), ("_cc", ["ccop"]):
            yield Gadget(f"jsr{cc}", ["base", "disp", "imm", *extra, *mem],
                         jsr, stores=True, file="m68k_stack")
            yield Gadget(f"jmp_ind{cc}", ["base", "disp", *extra, *mem],
                         jmp_indirect, loads=True, file="m68k_stack")
            yield Gadget(f"rts{cc}", [*extra, *mem], rts, loads=True,
                         file="m68k_stack")
        yield Gadget("link", ["d", "disp", *mem], link, stores=True,
                     file="m68k_stack")
        yield Gadget("unlk", ["d", *mem], unlk, loads=True,
                     file="m68k_stack")
        for store, kinds in (False, "dp"), (True, "dm"):
            for kind in kinds:
                # -(An) leaves An itself to TCG.
                for count in range(1, 16 if kind == "m" else 17):
                    yield Gadget(
                        f"movem_{'st' if store else 'ld'}_{kind}_{count}",
                        ["base", *(["disp"] if kind == "d" else []), "list",
                         *mem], movem(store, kind, count), loads=not store,
                        stores=store, raises=True, file="m68k_stack")

    # The translator's table

    def effects(self, spec):
        """ What the gadget reads and what it writes, of its words and
        STATE. """
        g = self.body(spec, rcg.CheckHarness())
        reads, writes = set(g.reads), set(g.writes)
        reads |= writes if spec.keeps else g.partial
        return ({x.strip("%[]") for x in reads} - {"hflags"},
                {x.strip("%[]") for x in writes})

    def write_table(self, out):
        super().write_table(out)
        p = lambda *a: print(*a, file=out)
        p("\n/* The globals that gadgets reach by themselves. */")
        p("enum {")
        for i, name in enumerate(STATE):
            p(f"    RCG_STATE_{name.upper()} = {i},")
        p("};\n")
        p("""/*
 * For each gadget, which of those it reads and which it writes; the same for
 * its operand words that are registers, a bit for each RCG_W_*; and whether it
 * may raise an exception other than for its access to memory.
 */
static const struct {
    uint16_t in, out;
    uint32_t words_in, words_out;
    bool raises;
} rcg_info[] = {""")
        state = {name: 1 << i for i, name in enumerate(STATE)}
        words = {name: 1 << (i + 1 + len(rcg.MEMORY_WORDS))
                 for i, name in enumerate(self.word_names)}
        for spec in self.specs:
            fields = [hex(sum(bits.get(x, 0) for x in names))
                      for bits in (state, words)
                      for names in self.effects(spec)]
            p(f"    {{ {', '.join(fields)}, "
              f"{'true' if spec.raises else 'false'} }},")
        p("};\n")

        names = {spec.name for spec in self.specs}

        def table(name, what, keys, *dims):
            """ rcg_<name>[], indexed by the places in dims, from what keys
            makes of them; 0 where there is no such gadget. """
            p(f"/* By {what} */")
            p(f"static const uint16_t rcg_{name}"
              f"{''.join(f'[{len(d)}]' for d in dims)} = {{")

            def rows(at, rest):
                if rest:
                    for i, x in enumerate(rest[0]):
                        rows([*at, (i, x)], rest[1:])
                    return
                gadget = keys(*(x for _, x in at))
                if gadget in names:
                    p("    " + "".join(f"[{i}]" for i, _ in at) +
                      f" = RCG_G_{gadget.upper()},")
            rows([], dims)
            p("};\n")

        table("moves", "size, source and destination",
              lambda z, s, d: f"move_{z}_{s}_{d}", SIZES, OPERANDS, OPERANDS)
        table("moveas", "size and source",
              lambda z, s: f"movea_{z}_{s}", SIZES, OPERANDS)
        table("ariths", "operation, size, source and destination",
              lambda o, z, s, d: f"{o}_{z}_{s}_{d}",
              ("or", "and", "sub", "add", "-", "eor", "cmp"), SIZES, OPERANDS,
              OPERANDS)
        table("addas", "whether it adds, whether of a long, and source",
              lambda o, z, s: f"{o}a_{z}_{s}", ("sub", "add"), "wl", OPERANDS)
        table("cmpas", "source", lambda s: f"cmpa_w_{s}", OPERANDS)
        table("tsts", "size and source", lambda z, s: f"tst_{z}_{s}", SIZES,
              OPERANDS)
        table("leas", "operand", lambda k: f"lea_{k}", OPERANDS)
        table("peas", "operand", lambda k: f"pea_{k}", OPERANDS)
        table("muls", "sign, whether of longs, and source",
              lambda n, z, s: f"mul{n}_{z}_{s}", "us", "wl", OPERANDS)
        table("shifts", "the instruction's bits 3 and 4, whether left, size "
              "and whether by\n * a register",
              lambda k, d, z, c: f"{k}{d}_{z}_{c}", ("as", "ls", "-", "ro"),
              "rl", SIZES, "ir")
        table("bits", "operation, whether the number is in a register, and "
              "destination", lambda o, n, d: f"{o}_{n}_{d}",
              ("btst", "bchg", "bclr", "bset"), "ir", OPERANDS)
        states = ("dynamic", *CC_OPS)
        table("branches", "CC_OP and condition", lambda s, c: f"b{c}_{s}",
              states, range(16))
        table("sets", "CC_OP and condition", lambda s, c: f"s{c}_{s}", states,
              range(16))
        table("flushes", "CC_OP", lambda s: f"flush_{s}", states)
        table("movems", "whether it loads, operand and number of registers",
              lambda o, k, n: f"movem_{o}_{k}_{n}", ("st", "ld"), OPERANDS,
              range(17))
        p("/* The kinds of operand. */")
        p("enum RCGOperand {")
        for name in OPERANDS:
            p(f"    RCG_OP_{name.upper()},")
        p("};")
        for i, state_name in enumerate(states):
            p(f"QEMU_BUILD_BUG_ON(CC_OP_{state_name.upper()} != {i});")


if __name__ == "__main__":
    rcg.main(M68K(), __doc__)
