#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
""" RCG's gadget generator for RV64 guests.

RCG, the rich code generator, runs a guest instruction under TCTI as one
gadget that does the whole instruction, where TCG would run a gadget for
each of its TCG ops: see docs/devel/tcg-rcg.rst. The tables below list the
instructions there is a gadget for, and rcg.c.inc picks from them.

Floating point runs on the host's FPU where that gives exactly what softfloat
does, flags included. The host computes with its default FPCR, so a gadget
takes its result if

- the guest rounds to nearest,
- the guest's NX flag is set already, for an operation that may be inexact, and
- the operands or the result show that no other flag is raised: a normal result
  above the smallest one cannot have overflowed, underflowed or come from a
  NaN.

Anything else, which includes every NaN, goes to the helper that TCG calls.

The options are those of every target's generator (see rcg.py).
"""

import functools
import os
import random
import sys

# The source tree's root, three levels above this file.
SRC = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..")

# What the generators of all targets share. It is imported without leaving
# bytecode in the source tree.
sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(SRC, "tcg", "aarch64-tcti"))
import rcg  # noqa: E402
import tcti_memory  # noqa: E402
from rcg import A, ADDR, B, OUT, R, T, w  # noqa: E402

WR = w(R)

#
# The tables: what there is a gadget for. In the lines of a body, {a} and {b}
# are the operands, {i} an immediate, {r} the result and {t} scratch, each with
# a w before for the 32-bit register.
#


def signed32(*lines):
    """ The lines of an instruction with a 32-bit result in {wr}. """
    return (*lines, "sxtw {r}, {wr}")


def compare(cond):
    return "cmp {a}, {b}", f"cset {{r}}, {cond}"


# Of two registers.
RR = {
    "add": ("add {r}, {a}, {b}",),
    "sub": ("sub {r}, {a}, {b}",),
    "and": ("and {r}, {a}, {b}",),
    "or": ("orr {r}, {a}, {b}",),
    "xor": ("eor {r}, {a}, {b}",),
    "sll": ("lsl {r}, {a}, {b}",),
    "srl": ("lsr {r}, {a}, {b}",),
    "sra": ("asr {r}, {a}, {b}",),
    "slt": compare("lt"),
    "sltu": compare("lo"),
    "addw": signed32("add {wr}, {wa}, {wb}"),
    "subw": signed32("sub {wr}, {wa}, {wb}"),
    "sllw": signed32("lsl {wr}, {wa}, {wb}"),
    "srlw": signed32("lsr {wr}, {wa}, {wb}"),
    "sraw": signed32("asr {wr}, {wa}, {wb}"),
    # M. The host's division by zero gives 0, RISC-V's all ones and the
    # dividend for the remainder.
    "mul": ("mul {r}, {a}, {b}",),
    "mulh": ("smulh {r}, {a}, {b}",),
    "mulhu": ("umulh {r}, {a}, {b}",),
    "mulhsu": ("umulh {r}, {a}, {b}", "and {t}, {b}, {a}, asr #63",
               "sub {r}, {r}, {t}"),
    "div": ("sdiv {r}, {a}, {b}", "cmp {b}, #0", "csinv {r}, {r}, xzr, ne"),
    "divu": ("udiv {r}, {a}, {b}", "cmp {b}, #0", "csinv {r}, {r}, xzr, ne"),
    "rem": ("sdiv {t}, {a}, {b}", "msub {r}, {t}, {b}, {a}"),
    "remu": ("udiv {t}, {a}, {b}", "msub {r}, {t}, {b}, {a}"),
    "mulw": signed32("mul {wr}, {wa}, {wb}"),
    "divw": signed32("sdiv {wr}, {wa}, {wb}", "cmp {wb}, #0",
                     "csinv {wr}, {wr}, wzr, ne"),
    "divuw": signed32("udiv {wr}, {wa}, {wb}", "cmp {wb}, #0",
                      "csinv {wr}, {wr}, wzr, ne"),
    "remw": signed32("sdiv {wt}, {wa}, {wb}", "msub {wr}, {wt}, {wb}, {wa}"),
    "remuw": signed32("udiv {wt}, {wa}, {wb}", "msub {wr}, {wt}, {wb}, {wa}"),
    # Zba
    **{f"sh{n}add": (f"add {{r}}, {{b}}, {{a}}, lsl #{n}",) for n in (1, 2, 3)},
    **{f"sh{n}add_uw": (f"add {{r}}, {{b}}, {{wa}}, uxtw #{n}",)
       for n in (1, 2, 3)},
    "add_uw": ("add {r}, {b}, {wa}, uxtw",),
    # Zbb
    "andn": ("bic {r}, {a}, {b}",),
    "orn": ("orn {r}, {a}, {b}",),
    "xnor": ("eon {r}, {a}, {b}",),
    "min": ("cmp {a}, {b}", "csel {r}, {a}, {b}, lt"),
    "max": ("cmp {a}, {b}", "csel {r}, {a}, {b}, gt"),
    "minu": ("cmp {a}, {b}", "csel {r}, {a}, {b}, lo"),
    "maxu": ("cmp {a}, {b}", "csel {r}, {a}, {b}, hi"),
    "rol": ("neg {t}, {b}", "ror {r}, {a}, {t}"),
    "ror": ("ror {r}, {a}, {b}",),
    "rolw": signed32("neg {wt}, {wb}", "ror {wr}, {wa}, {wt}"),
    "rorw": signed32("ror {wr}, {wa}, {wb}"),
    # Zbs
    "bset": ("mov {t}, #1", "lsl {t}, {t}, {b}", "orr {r}, {a}, {t}"),
    "bclr": ("mov {t}, #1", "lsl {t}, {t}, {b}", "bic {r}, {a}, {t}"),
    "binv": ("mov {t}, #1", "lsl {t}, {t}, {b}", "eor {r}, {a}, {t}"),
    "bext": ("lsr {r}, {a}, {b}", "and {r}, {r}, #1"),
    # Zicond
    "czero_eqz": ("cmp {b}, #0", "csel {r}, {a}, xzr, ne"),
    "czero_nez": ("cmp {b}, #0", "csel {r}, {a}, xzr, eq"),
}

# Of a register and an immediate, which the translator has made 64 bits wide:
# with those of Zbs, which change one bit, as ANDI, ORI and XORI.
RI = {
    "addi": ("add {r}, {a}, {i}",),
    "andi": ("and {r}, {a}, {i}",),
    "ori": ("orr {r}, {a}, {i}",),
    "xori": ("eor {r}, {a}, {i}",),
    "slti": ("cmp {a}, {i}", "cset {r}, lt"),
    "sltiu": ("cmp {a}, {i}", "cset {r}, lo"),
    "slli": ("lsl {r}, {a}, {i}",),
    "srli": ("lsr {r}, {a}, {i}",),
    "srai": ("asr {r}, {a}, {i}",),
    "addiw": signed32("add {wr}, {wa}, {wi}"),
    "slliw": signed32("lsl {wr}, {wa}, {wi}"),
    "srliw": signed32("lsr {wr}, {wa}, {wi}"),
    "sraiw": signed32("asr {wr}, {wa}, {wi}"),
    "slli_uw": ("mov {wr}, {wa}", "lsl {r}, {r}, {i}"),
    "rori": ("ror {r}, {a}, {i}",),
    "roriw": signed32("ror {wr}, {wa}, {wi}"),
    "bexti": ("lsr {r}, {a}, {i}", "and {r}, {r}, #1"),
}

# The upper half of a register that holds a float.
BOX = "#0xffffffff00000000"

# Of one register.
RX = {
    "mv": ("mov {r}, {a}",),
    "sext_w": ("sxtw {r}, {wa}",),
    "sext_b": ("sxtb {r}, {wa}",),
    "sext_h": ("sxth {r}, {wa}",),
    "zext_b": ("and {r}, {a}, #0xff",),
    "zext_h": ("and {r}, {a}, #0xffff",),
    "clz": ("clz {r}, {a}",),
    "clzw": ("clz {wr}, {wa}",),
    "ctz": ("rbit {r}, {a}", "clz {r}, {r}"),
    "ctzw": ("rbit {wr}, {wa}", "clz {wr}, {wr}"),
    "cpop": ("fmov d0, {a}", "cnt v0.8b, v0.8b", "addv b0, v0.8b",
             "fmov {wr}, s0"),
    "cpopw": ("fmov s0, {wa}", "cnt v0.8b, v0.8b", "addv b0, v0.8b",
              "fmov {wr}, s0"),
    "rev8": ("rev {r}, {a}",),
    "orc_b": ("fmov d0, {a}", "cmtst v0.8b, v0.8b, v0.8b", "fmov {r}, d0"),
    # FMV.W.X
    "box": ("mov {wr}, {wa}", f"orr {{r}}, {{r}}, {BOX}"),
}

# Branches: the host's condition for a comparison of rs1 and rs2, of rs1 and
# x0, and of x0 and rs2, for those that exist.
BRANCHES = {
    "beq": "eq", "bne": "ne", "blt": "lt", "bge": "ge", "bltu": "lo",
    "bgeu": "hs",
}
BRANCHES_ZERO = {
    "beqz": "eq", "bnez": "ne", "bltz": "lt", "bgez": "ge", "bgtz": "gt",
    "blez": "le",
}

# The width of a load and whether it extends with the sign.
LOADS = {
    "lb": (8, True), "lbu": (8, False), "lh": (16, True), "lhu": (16, False),
    "lw": (32, True), "lwu": (32, False), "ld": (64, False),
    "flw": (32, False),
}
STORES = {"sb": 8, "sh": 16, "sw": 32, "sd": 64}

# Floating point: the letter of the format, and what the host calls its
# registers, with the bits of its values.
FORMATS = {"s": ("s", 32), "d": ("d", 64)}

# The operations that round: the host's instruction with the operands n, m and
# a, how many there are, and when a result of zero is exact: always, if one of
# the operands named is zero, or "" where that is not known.
ARITH = {
    "fadd": ("fadd {r}, {n}, {m}", 2, "always"),
    "fsub": ("fsub {r}, {n}, {m}", 2, "always"),
    "fmul": ("fmul {r}, {n}, {m}", 2, "nm"),
    "fdiv": ("fdiv {r}, {n}, {m}", 2, "n"),
    "fsqrt": ("fsqrt {r}, {n}", 1, "always"),
    "fmadd": ("fmadd {r}, {n}, {m}, {a}", 3, ""),
    "fmsub": ("fnmsub {r}, {n}, {m}, {a}", 3, ""),
    "fnmsub": ("fmsub {r}, {n}, {m}, {a}", 3, ""),
    "fnmadd": ("fnmadd {r}, {n}, {m}, {a}", 3, ""),
}
# The comparisons, by the host's condition.
COMPARE = {"feq": "eq", "flt": "mi", "fle": "ls"}
MINMAX = {"fmin": "fminnm", "fmax": "fmaxnm"}
SIGNS = ("fsgnj", "fsgnjn", "fsgnjx")
# Of one operand and itself: FMV.S, FNEG.S and FABS.S. Those of doubles are MV,
# XORI and ANDI.
SIGNS_ONE = {"fmv_s": None, "fneg_s": "eor {x}, {x}, #0x80000000",
             "fabs_s": "and {x}, {x}, #0xffffffff7fffffff"}

# The rounding modes that an instruction can name, and the letter of the
# host's conversion to integer for each. "dyn" is that in frm, which a gadget
# does if it is RNE.
ROUNDING = {"rne": (0, "n"), "rtz": (1, "z"), "rdn": (2, "m"), "rup": (3, "p"),
            "rmm": (4, "a"), "dyn": (7, "n")}

TO_INT = ("w", "wu", "l", "lu")

# Neighbors that one gadget runs together: those that are most often run in
# Linux guests, by a compiler, a compressor, Python and short processes.
PAIRS = (
    ("mv", "mv"), ("add", "add"), ("slli", "srli"), ("slli", "add"),
    ("add", "lbu"), ("lbu", "add"), ("addi", "sd"), ("addi", "sb"),
    ("ld", "addi"), ("sd", "addi"), ("add", "ld"), ("lbu", "lbu"),
    ("addi", "addi"), ("add", "addi"), ("or", "or"), ("srliw", "slliw"),
    ("slliw", "srliw"), ("slliw", "or"), ("or", "xor"), ("srli", "add"),
    ("slli", "or"), ("or", "lbu"), ("lbu", "slli"), ("addw", "addw"),
    ("lw", "lw"), ("ld", "mv"), ("mv", "ld"), ("xor", "xor"),
    ("srliw", "srliw"), ("or", "addw"), ("sb", "addi"), ("add", "lw"),
    ("ld", "add"), ("slli", "slli"), ("srliw", "or"), ("xor", "or"),
)
# The same of an instruction and the branch after it.
BRANCH_PAIRS = (
    ("addi", "bltu"), ("addi", "beq"), ("addi", "bne"), ("andi", "bnez"),
    ("andi", "beqz"), ("sb", "bne"),
)


class Insn(rcg.Gadget):
    """ An instruction's gadget: body(g) writes it with the Body g. """

    body = None
    file = "int"

    def __init__(self, name, words, body, **kw):
        self.body = body
        self.file = kw.pop("file", "int")
        # The branch that this joins to first
        self.branch = kw.pop("branch", None)
        super().__init__(name, words, **kw)


class Adjacent(rcg.Pair):
    """ Two LDs or two SDs with the same base, the second of the 8 bytes after
    those of the first or, with down, before. Functions save registers so. The
    first of two LDs does not load the base. """

    def __init__(self, first, second, down):
        super().__init__(first, second)
        self.name += "_down" if down else "_up"
        self.down = down


class RISCVBody(rcg.Body):
    helper_prefix = "target_riscv_helper_"

    def store(self, *args, **kw):
        super().store(*args, **kw)
        # In a slow path, the ordered twin's barrier must also order the store
        # after loads: cputlb's helper does not, as Ztso is not the order it
        # knows, and some of TCG's loads have no barrier after them.
        assert not self.spec.ordered or "dmb ishst" in self.cold
        self.cold = ["dmb ish" if line == "dmb ishst" else line
                     for line in self.cold]

    def fp_load(self, fmt, *words):
        """ d0 or s0 and up = the registers at words, after checking that
        singles are boxed: if one is not, goes to the slow path, whose label
        it returns. """
        f, bits = FORMATS[fmt]
        slow, _ = self._labels()
        if bits == 32:
            regs = (A, B, T)[:len(words)]
            for reg, word in zip(regs, words):
                self.emit(f"ldr {reg}, [{self.env}, {self.word(word)}]")
            for reg in regs[1:]:
                self.emit(f"and {A}, {A}, {reg}")
            self.emit(f"mvn {A}, {A}, asr #32", f"cbnz {A}, {slow}f")
        for n, word in enumerate(words):
            self.emit(f"ldr {f}{n}, [{self.env}, {self.word(word)}]")
        return slow

    def fp_status(self, slow, rm, inexact=True):
        """ Goes to slow unless the guest rounds as the instruction with the
        rounding mode rm can expect of the host, and, with inexact, NX is set
        already. """
        if inexact or rm == "dyn":
            # Both are in one word: see RISCV.assumptions.
            self.emit(f"ldr {T}, [{self.env}, %[fp_state]]")
        if inexact:
            self.emit(f"tbz {T}, %[fp_inexact], {slow}f")
        if rm == "dyn":
            self.emit(f"tst {T}, #0xff", f"b.ne {slow}f")

    def fp_result(self, slow, fmt, zero):
        """ R = the result in d2 or s2, if it is a normal number above the
        smallest one, or a zero that is exact: always, or only if one of the
        registers in zero is one. """
        f, bits = FORMATS[fmt]
        at, exp, most = (52, 11, 2044) if bits == 64 else (23, 8, 252)
        r = R if bits == 64 else WR
        odd, ok = self._labels() if zero else (slow, None)
        self.emit(f"fmov {r}, {f}2", f"ubfx {T}, {R}, #{at}, #{exp}",
                  f"sub {T}, {T}, #2", f"cmp {T}, #{most}", f"b.hi {odd}f")
        if zero:
            self.emit(f"{ok}:")
            self.cold += [f"{odd}:", f"fcmp {f}2, #0.0", f"b.ne {slow}f"]
            if zero == "always":
                self.cold.append(f"b {ok}b")
            else:
                for reg in zero:
                    self.cold += [f"fcmp {reg}, #0.0", f"b.eq {ok}b"]
                self.cold.append(f"b {slow}f")
        self.box(fmt)

    def box(self, fmt):
        if FORMATS[fmt][1] == 32:
            self.emit(f"orr {R}, {R}, {BOX}")

    def fp_end(self, slow, helper, words, rm=None):
        """ Stores R in d, and writes the slow path that gets it from the
        helper, with the values at words, after setting the rounding mode as
        TCG does before one that uses it. """
        join, _ = self._labels()
        self.emit(f"{join}:", f"str {R}, [{self.env}, {self.word('d')}]")
        keep = [self.word(word) for word in (*words, "d")]
        store = []
        if rm:
            save, restore = self._save(keep)
            store = [*save, f"mov x0, {self.env}",
                     f"mov w1, #{ROUNDING[rm][0]}",
                     f"bl {self.c_symbol('set_rounding_mode')}", *restore]
        self.call_helper(
            slow, join, helper,
            [f"ldr x{n}, [{self.env}, {self.word(word)}]"
             for n, word in enumerate(words, 1)],
            store=store, keep=keep, raises=bool(rm), result=R)


def lines_body(lines, words):
    """ The body of an instruction of RR, RI or RX. """
    def body(g):
        for reg, name, word in (A, "{a}", "s1"), (B, "{b}", "s2"):
            if word in words:
                # Only the lower half, if that is all it uses
                g.read_env(reg, word, 64 if name in " ".join(lines) else 32)
        regs = {"a": A, "b": B, "r": R, "t": T}
        if "imm" in words:
            regs["i"] = g.word("imm")
        regs |= {"w" + name: w(reg) for name, reg in regs.items()}
        g.emit(*(line.format(**regs) for line in lines))
        g.write_env(R, "d")
    return body


def branch_body(cond, zero, words=("s1", "s2")):
    def body(g):
        g.read_env(A, words[0])
        if zero:
            g.emit(f"cmp {A}, #0")
        else:
            g.read_env(B, words[1])
            g.emit(f"cmp {A}, {B}")
        g.branch(cond)
    return body


def address(g):
    g.read_env(ADDR, "s1")
    g.emit(f"add {ADDR}, {ADDR}, {g.word('ofs')}")


def load_body(name, align):
    width, signed = LOADS[name]

    def body(g):
        address(g)
        g.load(A, ADDR, width, signed=signed, align=align)
        if name == "flw":
            g.emit(f"orr {A}, {A}, {BOX}")
        g.write_env(A, "d")
    return body


def store_body(width, align):
    def body(g):
        address(g)
        g.read_env(A, "s2", 64 if width == 64 else 32)
        g.store(A, ADDR, width, align=align)
    return body


def adjacent_body(g, pair):
    """ Makes one lookup for both accesses. If it misses, or they are not all
    in one page, each does its own. """
    store = pair.stores
    slow = "90"
    g.set_aside(slow)
    # In A is what is at the lower address.
    low, first, second = ("2ofs", B, A) if pair.down else ("ofs", A, B)
    g.emit(f"ldr {ADDR}, [{g.env}, {g.word('s1')}]",
           f"add {ADDR}, {ADDR}, {g.word(low)}")
    if store:
        g.emit(f"ldr {first}, [{g.env}, {g.word('s2')}]",
               f"ldr {second}, [{g.env}, {g.word('2s2')}]")
    if pair.ordered:
        # LDAPR and STLR are atomic, and do not fault, if aligned.
        g.emit(".arch_extension rcpc", f"tst {ADDR}, #7", f"b.ne {slow}f")
    g.emit(*tcti_memory.create_tlb_fastpath(
        is_write=store, size=16, addr=ADDR, miss_label=slow, env=g.env,
        tlb=g.word("tlb"),
        cmp_operand="tlb_cmp_write" if store else "tlb_cmp_read"),
        f"add {OUT}, {OUT}, {ADDR}")
    if pair.ordered:
        insn = "stlr" if store else "ldapr"
        g.emit(f"add {T}, {OUT}, #8")
        at = {A: OUT, B: T}
        g.emit(*(f"{insn} {reg}, [{at[reg]}]" for reg in (first, second)))
    else:
        g.emit(f"{'stp' if store else 'ldp'} {A}, {B}, [{OUT}]")
    if not store:
        g.write_env(first, "d")
        g.write_env(second, "2d")


def pc_body(g):
    g.read_env(A, "%[pc]")
    g.emit(f"add {R}, {A}, {g.word('imm')}")
    g.write_env(R, "d")


def li_body(g):
    g.write_env(g.word("imm"), "d")


def jr_body(g):
    g.read_env(A, "s1")
    g.emit(f"add {ADDR}, {A}, {g.word('imm')}", f"and {ADDR}, {ADDR}, #-2")
    g.write_env(ADDR, "%[pc]")
    g.lookup_tb(ADDR, "flags", "cs_base")


def lookup_body(g):
    g.read_env(ADDR, "%[pc]")
    g.lookup_tb(ADDR, "flags", "cs_base")


def arith_body(op, fmt, rm):
    insn, count, zero = ARITH[op]
    f = FORMATS[fmt][0]
    if zero != "always":
        zero = [f"{f}{'nm'.index(operand)}" for operand in zero]

    def body(g):
        words = ["s1", "s2", "s3"][:count]
        slow = g.fp_load(fmt, *words)
        g.fp_status(slow, rm)
        # The third operand is in v2, which the result may overwrite.
        g.emit(insn.format(r=f"{f}2", n=f"{f}0", m=f"{f}1", a=f"{f}2"))
        g.fp_result(slow, fmt, zero)
        g.fp_end(slow, f"{op}_{fmt}", words, rm)
    return body


def compare_body(op, fmt):
    def body(g):
        f = FORMATS[fmt][0]
        slow = g.fp_load(fmt, "s1", "s2")
        g.emit(f"fcmp {f}0, {f}1", f"b.vs {slow}f",
               f"cset {R}, {COMPARE[op]}")
        g.fp_end(slow, f"{op}_{fmt}", ["s1", "s2"])
    return body


def minmax_body(op, fmt):
    def body(g):
        f, bits = FORMATS[fmt]
        slow = g.fp_load(fmt, "s1", "s2")
        g.emit(f"fcmp {f}0, {f}1", f"b.vs {slow}f",
               f"{MINMAX[op]} {f}0, {f}0, {f}1",
               f"fmov {R if bits == 64 else WR}, {f}0")
        g.box(fmt)
        g.fp_end(slow, f"{op}_{fmt}", ["s1", "s2"])
    return body


def boxed(g, *regs):
    """ Makes each of regs that does not hold a boxed single the default NaN,
    as the instructions do that are not arithmetic. """
    for reg in regs:
        nan, ok = g._labels()
        g.emit(f"mvn {T}, {reg}, asr #32", f"cbnz {T}, {nan}f", f"{ok}:")
        g.cold += [f"{nan}:", f"movn {reg}, #0xffff",
                   f"movk {reg}, #0x7fc0, lsl #16", f"b {ok}b"]


def sign_body(op, fmt):
    def body(g):
        g.read_env(A, "s1")
        g.read_env(B, "s2")
        sign = 63
        if fmt == "s":
            sign = 31
            boxed(g, A, B)
        if op == "fsgnjx":
            g.emit(f"eor {B}, {B}, {A}")
        elif op == "fsgnjn":
            g.emit(f"mvn {B}, {B}")
        g.emit(f"lsr {T}, {B}, #{sign}", f"bfi {A}, {T}, #{sign}, #1")
        g.write_env(A, "d")
    return body


def sign_one_body(line):
    def body(g):
        g.read_env(A, "s1")
        boxed(g, A)
        if line:
            g.emit(line.format(x=A))
        g.write_env(A, "d")
    return body


def to_int_body(to, fmt, rm):
    """ FCVT to the integer to, whose slow path does what does not fit. """
    def body(g):
        f = FORMATS[fmt][0]
        slow = g.fp_load(fmt, "s1")
        g.fp_status(slow, rm)
        letter = ROUNDING[rm][1]
        if to == "lu":
            # Less than 0, or a NaN
            g.emit(f"fcmp {f}0, #0.0", f"b.lt {slow}f",
                   f"fcvt{letter}u {R}, {f}0", f"cmn {R}, #1",
                   f"b.eq {slow}f")
        else:
            g.emit(f"fcvt{letter}s {R}, {f}0", f"fcmp {f}0, {f}0",
                   f"b.vs {slow}f")
            if to == "l":
                # V is set for the lowest by the first and the highest by the
                # second.
                g.emit(f"cmp {R}, #1", f"ccmn {R}, #1, #1, vc")
                g.emit(f"b.vs {slow}f")
            else:
                g.emit(f"cmp {R}, {w(R)}, {'sxtw' if to == 'w' else 'uxtw'}",
                       f"b.ne {slow}f")
                if to == "wu":
                    g.emit(f"sxtw {R}, {WR}")
        g.fp_end(slow, f"fcvt_{to}_{fmt}", ["s1"], rm)
    return body


def exact(fmt, frm):
    """ Whether the conversion from frm to fmt is always exact. """
    return fmt == "d" and frm in ("w", "wu", "s")


def from_int_body(fmt, frm, rm):
    def body(g):
        f, bits = FORMATS[fmt]
        slow, _ = g._labels()
        src = B if frm.startswith("l") else w(B)
        g.read_env(B, "s1", 64 if frm.startswith("l") else 32)
        if rm:
            g.fp_status(slow, rm, not exact(fmt, frm))
        g.emit(f"{'u' if frm.endswith('u') else 's'}cvtf {f}0, {src}",
               f"fmov {R if bits == 64 else WR}, {f}0")
        g.box(fmt)
        if rm:
            g.fp_end(slow, f"fcvt_{fmt}_{frm}", ["s1"], rm)
        else:
            g.write_env(R, "d")
    return body


def fp_convert_body(fmt, rm):
    """ FCVT.S.D, or FCVT.D.S, which is exact. """
    def body(g):
        frm = {"s": "d", "d": "s"}[fmt]
        slow = g.fp_load(frm, "s1")
        if rm or fmt == "s":
            g.fp_status(slow, rm, fmt == "s")
        if fmt == "d":
            g.emit("fcmp s0, s0", f"b.vs {slow}f", "fcvt d0, s0",
                   f"fmov {R}, d0")
        else:
            # A zero is exact only if it was one.
            g.emit("fcvt s2, d0")
            g.fp_result(slow, fmt, ["d0"])
        g.fp_end(slow, f"fcvt_{fmt}_{frm}", ["s1"], rm)
    return body


class RISCV(rcg.Target):
    files = ("int", "mem", "fp", "pair")
    # imm is any 64 bits, and ofs the displacement of a load or a store.
    # n1 and n2 are the operands of a branch that is the second of a pair.
    word_names = ("d", "s1", "s2", "s3", "ofs", "imm", "n1", "n2", "flags",
                  "cs_base", *rcg.LOOKUP_WORDS)
    narrow = ("d", "s1", "s2", "s3", "ofs", "n1", "n2")
    body_class = RISCVBody
    operands = {
        "pc": "offsetof(CPURISCVState, pc)",
        # frm, in the low byte, and in the high half fp_status with the flags
        # first
        "fp_state": "offsetof(CPURISCVState, frm)",
        "fp_inexact": "32 + __builtin_ctz(float_flag_inexact)",
        **rcg.LOOKUP_OPERANDS,
    }
    assumptions = (
        "float_flag_inexact >= 1 << 16",
        "sizeof_field(CPURISCVState, frm) != 1",
        "offsetof(CPURISCVState, frm) % 8",
        "offsetof(CPURISCVState, fp_status) != "
        "offsetof(CPURISCVState, frm) + 4",
    )

    def __init__(self):
        super().__init__()
        self.harness = rcg.TctiHarness("addi_env_goto_tb")

    def gadgets(self):
        for name, lines in RR.items():
            words = ["d", "s1", "s2"]
            yield Insn(name, words, lines_body(lines, words))
        for name, lines in RI.items():
            words = ["d", "s1", "imm"]
            yield Insn(name, words, lines_body(lines, words))
        for name, lines in RX.items():
            words = ["d", "s1"]
            yield Insn(name, words, lines_body(lines, words))
        yield Insn("li", ["d", "imm"], li_body, pure=True)
        # The pc plus an immediate: AUIPC and the link of a call
        yield Insn("auipc", ["d", "imm"], pc_body, pure=True)

        for name, cond in BRANCHES.items():
            yield Insn(name, ["s1", "s2"], branch_body(cond, False),
                       branches=True)
        for name, cond in BRANCHES_ZERO.items():
            yield Insn(name, ["s1"], branch_body(cond, True), branches=True)
        state = ["flags", "cs_base", *rcg.LOOKUP_WORDS]
        yield Insn("jr", ["s1", "imm", *state], jr_body)
        # A jump that has set the pc
        yield Insn("lookup", state, lookup_body)

        yield from self.memory_gadgets()
        yield from self.fp_gadgets()
        yield from self.branch_pairs()
        for pairs in self.pairs().values():
            yield from pairs

    def by_name(self):
        """ The gadgets that are in a pair, by their names. """
        by_name = {spec.name: spec for spec in self.memory_gadgets()}
        for name, lines in {**RR, **RI, **RX}.items():
            words = ["d", "s1", *(["s2"] if name in RR else
                                  ["imm"] if name in RI else [])]
            by_name[name] = Insn(name, words, lines_body(lines, words))
        return by_name

    def branch_pairs(self):
        """ The gadgets for BRANCH_PAIRS, which also do the jump. """
        def joined(first, name):
            zero = name in BRANCHES_ZERO
            words = ["n1"] if zero else ["n1", "n2"]
            branch = branch_body({**BRANCHES, **BRANCHES_ZERO}[name], zero,
                                 words)

            def body(g):
                first.body(g)
                branch(g)
            return Insn(f"{first.name}_{name}", [*first.words, *words], body,
                        file="pair", first=first, branches=True,
                        ordered=first.ordered, branch=name)

        by_name = self.by_name()
        for first, name in BRANCH_PAIRS:
            yield joined(by_name[first], name)
            if first + "_ord" in by_name:
                yield joined(by_name[first + "_ord"], name)

    def pairs(self):
        """ The Pairs, by the name of the array for them. """
        by_name = self.by_name()
        tables = {"rcg_pairs": [], "rcg_pairs_up": [], "rcg_pairs_down": []}
        for suffix in ("", "_ord"):
            for names in PAIRS:
                pair = [by_name.get(name + suffix) or by_name[name]
                        for name in names]
                if not suffix or any(spec.ordered for spec in pair):
                    tables["rcg_pairs"].append(rcg.Pair(*pair))
            for name in ("ld", "sd"):
                spec = by_name[name + suffix]
                tables["rcg_pairs_up"].append(Adjacent(spec, spec, False))
                tables["rcg_pairs_down"].append(Adjacent(spec, spec, True))
        return tables

    def memory_gadgets(self):
        def forms(name, words, body, width, **kw):
            """ The plain one, its twin for Ztso, and the one for a CPU without
            misaligned accesses. """
            yield Insn(name, words, body(False), file="mem", **kw)
            yield Insn(name + "_ord", words, body(False), file="mem",
                       ordered=True, **kw)
            if width > 8:
                yield Insn(name + "_align", words, body(True), file="mem",
                           **kw)

        for name, (width, _) in LOADS.items():
            yield from forms(name, ["d", "s1", "ofs", "oi", "tlb"],
                             functools.partial(load_body, name), width,
                             loads=True)
        for name, width in STORES.items():
            yield from forms(name, ["s2", "s1", "ofs", "oi", "tlb"],
                             functools.partial(store_body, width), width,
                             stores=True)

    def fp_gadgets(self):
        def insn(name, count, body):
            return Insn(name, ["d", "s1", "s2", "s3"][:count + 1], body,
                        file="fp")

        for fmt in FORMATS:
            for op, (_, count, _) in ARITH.items():
                for rm in ("rne", "dyn"):
                    yield insn(f"{op}_{fmt}_{rm}", count,
                               arith_body(op, fmt, rm))
            for op in COMPARE:
                yield insn(f"{op}_{fmt}", 2, compare_body(op, fmt))
            for op in MINMAX:
                yield insn(f"{op}_{fmt}", 2, minmax_body(op, fmt))
            for op in SIGNS:
                yield insn(f"{op}_{fmt}", 2, sign_body(op, fmt))
            for to in TO_INT:
                for rm in ROUNDING:
                    yield insn(f"fcvt_{to}_{fmt}_{rm}", 1,
                               to_int_body(to, fmt, rm))
                # One that is exact does not round, but an frm that is not
                # valid makes it illegal.
                for rm in (None if exact(fmt, to) else "rne", "dyn"):
                    yield insn(f"fcvt_{fmt}_{to}_{rm or 'any'}", 1,
                               from_int_body(fmt, to, rm))
        for op, line in SIGNS_ONE.items():
            yield insn(op, 1, sign_one_body(line))
        for fmt, rms in ("s", ("rne", "dyn")), ("d", (None, "dyn")):
            frm = {"s": "d", "d": "s"}[fmt]
            for rm in rms:
                yield insn(f"fcvt_{fmt}_{frm}_{rm or 'any'}", 1,
                           fp_convert_body(fmt, rm))

    def file(self, spec):
        return "pair" if isinstance(spec, rcg.Pair) else spec.file

    def write(self, g):
        g.spec.body(g)

    def write_pair(self, g, pair):
        if isinstance(pair, Adjacent):
            adjacent_body(g, pair)

    def write_table(self, out):
        super().write_table(out)
        index = {spec.name: i for i, spec in enumerate(
            spec for spec in self.gadgets() if not isinstance(spec, rcg.Pair))}
        print("static const struct {\n    const void *first;\n"
              "    int branch;\n    const RCGGadget *both;\n"
              "} rcg_branch_pairs[] = {", file=out)
        for spec in self.branch_pairs():
            print(f"    {{ rcg_gadget_{spec.first.name}, "
                  f"RCG_G_{spec.branch.upper()}, "
                  f"&rcg_gadgets[{index[spec.name]}] }},", file=out)
        print("};\n", file=out)
        for name, pairs in self.pairs().items():
            self.write_pair_table(pairs, out, name)


#
# The cases of the tests in tests/tcg/riscv64/system: each is a kind, for how
# the test sets its operands, which are a1, a2 and fa1, fa2, fa3, and the
# instructions.
#


def mnemonic(name):
    """ The assembler's name of an instruction whose name here is name. """
    return name.replace("_", ".")


def int_insns():
    """ Every integer instruction with its operands to be filled in, and how
    many registers it reads. """
    for name in RR:
        yield mnemonic(name) + " {d}, {n}, {m}", 2
    small = (0, 1, -1, 255, 2047, -2048)
    for name, imms in {
            **dict.fromkeys(("addi", "andi", "ori", "xori", "slti", "sltiu",
                             "addiw"), small),
            **dict.fromkeys(("slli", "srli", "srai", "rori", "slli_uw",
                             "bexti", "bseti", "bclri", "binvi"),
                            (0, 1, 31, 32, 33, 63)),
            **dict.fromkeys(("slliw", "srliw", "sraiw", "roriw"),
                            (0, 1, 15, 31))}.items():
        for imm in imms:
            yield f"{mnemonic(name)} {{d}}, {{n}}, {imm}", 1
    for name in ("clz", "clzw", "ctz", "ctzw", "cpop", "cpopw", "sext.b",
                 "sext.h", "zext.h", "rev8", "orc.b", "mv", "sext.w"):
        yield name + " {d}, {n}", 1


def int_cases():
    for insn, count in int_insns():
        for d, s1, s2 in (("a0", "a1", "a2"), ("a1", "a1", "a2"),
                          ("a2", "a1", "a2"), ("a0", "a1", "a1"),
                          ("a0", "zero", "a2"), ("a0", "a1", "zero"),
                          ("zero", "a1", "a2")):
            if count == 2 or s2 == "a2":
                yield "INT", insn.format(d=d, n=s1, m=s2)
    # Constants, and what an ADDI after one makes of it
    for insn in ("lui a0, 0x12345", "lui a0, 0x80000", "li a0, -5",
                 "auipc a0, 0", "auipc a0, 0xfffff", "li a0, 1"):
        yield "INT", insn
        for more in ("addi a0, a0, -1", "addiw a0, a0, -1",
                     "addiw a0, a0, 2047", "addi a2, a0, 5",
                     "addi a0, a0, 3; addi a0, a0, 3", "addiw a0, a0, 0",
                     "nop; addi a0, a0, 7"):
            yield "INT", f"{insn}; {more}"


def branch_cases():
    """ Branches and jumps, each with both ways in its page, and with one in
    another. """
    after = "addi a3, a3, 1; 1: addi a4, a4, 3"
    pairs = ("a1, a2", "a1, zero", "zero, a2", "a1, a1")
    insns = [f"{name} {regs}, 1f; {after}"
             for name in BRANCHES for regs in pairs]
    for first, branch in BRANCH_PAIRS:
        for d in "a1", "a5":
            insn = {"addi": f"addi {d}, a1, 1", "andi": f"andi {d}, a1, 0x88",
                    "sb": "sb a1, 0(a3)"}[first]
            both = "" if branch in BRANCHES_ZERO else ", a2"
            insns.append(f"{insn}; {branch} {d}{both}, 1f; {after}")
    insns += [
        f"j 1f; {after}", f"jal a0, 1f; {after}",
        # Indirect ones, to an even and an odd address and with an offset
        f"la a5, 1f; jr a5; {after}", f"la a5, 1f; jalr a0, 0(a5); {after}",
        f"la a5, 1f; jr 1(a5); {after}", f"la a5, 1f; jalr a5, 0(a5); {after}",
        f"la a5, 1f - 1000; jalr a0, 1000(a5); {after}",
        # A target that depends on the operands
        "la a5, 1f; andi a6, a1, 4; add a5, a5, a6; jr a5; "
        "1: addi a3, a3, 1; addi a4, a4, 3",
        # AUIPC and JALR, as a call is
        f"auipc a0, 0; jalr a0, 12(a0); {after}",
        f"auipc a0, 0; jalr a6, 12(a0); {after}",
    ]
    for insn in insns:
        yield "BRANCH", insn
        # The target is the first instruction of a page.
        size = 4 * (insn.split("1: ")[0].count(";") + insn.count("la "))
        yield "BRANCH", f".space {4096 - size}; {insn}"
    # With Zicfilp, which these turn on with mseccfg.MLPE for good, an indirect
    # jump must go to an LPAD, if it is through other registers than ra, t0, t2.
    for insn in ("la a5, 1f; jr a5", "auipc a5, 0; jalr a0, 12(a5)",
                 "auipc a5, 0; jalr a5, 12(a5)", "auipc t0, 0; jalr a0, 12(t0)",
                 "auipc t2, 0; jalr a0, 12(t2)"):
        for target in ("addi a3, a3, 1", "lpad 0", "lpad 1"):
            yield "BRANCH", (f"csrs 0x747, t5; {insn}; addi a4, a4, 1; "
                             f"1: {target.replace('lpad', 'auipc zero,')}; "
                             "addi a4, a4, 3")


def fp_insns():
    """ Every floating-point instruction, and whether it rounds. """
    for fmt in FORMATS:
        for op, (_, count, _) in ARITH.items():
            yield (f"{op}.{fmt} fa0, " +
                   ", ".join(("fa1", "fa2", "fa3")[:count]), True)
        for op in COMPARE:
            yield f"{op}.{fmt} a0, fa1, fa2", False
        for op in (*MINMAX, *SIGNS):
            yield f"{op}.{fmt} fa0, fa1, fa2", False
        for op in SIGNS:
            yield f"{op}.{fmt} fa0, fa1, fa1", False
        yield f"fclass.{fmt} a0, fa1", False
        for to in TO_INT:
            yield f"fcvt.{to}.{fmt} a0, fa1", True
            yield f"fcvt.{fmt}.{to} fa0, a1", True
    yield "fcvt.s.d fa0, fa1", True
    yield "fcvt.d.s fa0, fa1", True
    for insn in ("fmv.x.w a0, fa1", "fmv.w.x fa0, a1", "fmv.x.d a0, fa1",
                 "fmv.d.x fa0, a1"):
        yield insn, False


def fp_cases():
    for insn, rounds in fp_insns():
        single = ".s" in insn.split()[0] and not insn.startswith("fcvt.s.d")
        kind = "F32" if single else "F64"
        if not rounds:
            yield kind, insn
            continue
        for rm in ROUNDING:
            # An exact conversion's rounding mode is in no assembler's syntax.
            if insn.startswith(("fcvt.d.w", "fcvt.d.s")):
                case = exact_insn(insn, rm)
            else:
                case = f"{insn}, {rm}"
            yield kind + "_DYN" * (rm == "dyn"), case
    # Destinations that are operands
    for insn in ("fadd.d fa1, fa1, fa2", "fmadd.d fa3, fa1, fa2, fa3",
                 "fmul.s fa2, fa1, fa2", "fcvt.w.d zero, fa1, rtz"):
        yield "F32" if ".s" in insn else "F64", insn
    # Two rounding modes in one TB, of which TCG keeps track
    yield "F64_DYN", ("fcvt.w.d a0, fa1, rtz; fadd.d fa0, fa1, fa2; "
                      "fclass.d a2, fa0; fdiv.d fa0, fa1, fa2, rtz; "
                      "fcvt.l.d a4, fa1, rtz; fsub.d fa3, fa1, fa2, rup; "
                      "fadd.d fa4, fa1, fa2")
    # The same with an operand that is not boxed in between
    for rm in ROUNDING:
        yield "F64_DYN" if rm == "dyn" else "F64", (
            f"fdiv.d fa0, fa2, fa3, {rm}; {exact_insn('fcvt.d.s fa0', rm)}; "
            f"fdiv.d fa4, fa2, fa3, {rm}; fdiv.d fa5, fa2, fa3")
    # mstatus.FS from Initial to Dirty, also where the next TB is another
    for insn in ("fadd.d fa0, fa1, fa2", "fld fa0, 0(a3)", "fmv.d fa0, fa1",
                 "fsgnj.s fa0, fa1, fa2", "fcvt.d.w fa0, a1", "fmv.x.d a0, fa1",
                 "fmv.d.x fa0, a1", "fsd fa1, 0(a3)", "flw fa0, 0(a3)"):
        yield "F64", f"csrc mstatus, t6; {insn}; csrr a7, mstatus"
        yield "F64", (f"csrc mstatus, t6; {insn}; la a5, 1f; jr a5; 1: "
                      "fadd.d fa2, fa2, fa3; csrr a7, mstatus")


def exact_insn(insn, rm):
    """ FCVT.D.W, FCVT.D.WU or FCVT.D.S with a rounding mode, as a number. """
    name = insn.split()[0]
    funct7, rs2 = {"fcvt.d.w": (0x69, 0), "fcvt.d.wu": (0x69, 1),
                   "fcvt.d.s": (0x21, 0)}[name]
    source = 11  # a1 or fa1; and fa0
    word = funct7 << 25 | rs2 << 20 | source << 15 | 10 << 7 | 0x53
    return f".4byte {word:#x} | {ROUNDING[rm][0]} << 12 # {name}"


def memory_insns():
    """ Every load and store, at an offset from a3, with its size and whether
    it is a store. """
    for name, (width, _) in LOADS.items():
        yield name, "fa0" if name == "flw" else "a0", width // 8, False
    yield "fld", "fa0", 8, False
    for name, width in STORES.items():
        yield name, "a1", width // 8, True
    yield "fsw", "fa1", 4, True
    yield "fsd", "fa1", 8, True


def memory_cases():
    for name, reg, size, store in memory_insns():
        for ofs in (0, 5, -8, 2047):
            yield "MEM", f"{name} {reg}, {ofs}(a3)"
        if store:
            yield "MEM", f"{name} {'f' * (reg[0] == 'f')}a3, 0(a3)"
            if reg == "a1":
                yield "MEM", f"{name} zero, 8(a3)"
        elif reg == "a0":
            yield "MEM", f"{name} a3, 0(a3)"
            yield "MEM", f"{name} zero, 0(a3)"
    for _, insns in two_cases():
        yield "MEM", insns


def two_cases():
    """ Two accesses in a row, of which one gadget may do both. """
    for regs in (("ld", "a0", "a1"), ("ld", "a0", "a0"), ("ld", "a3", "a0"),
                 ("ld", "a0", "a3"), ("ld", "zero", "a0"), ("ld", "a0", "zero"),
                 ("sd", "a1", "a2"), ("sd", "a3", "a1"), ("sd", "a1", "zero"),
                 ("fld", "fa0", "fa1"), ("fsd", "fa1", "fa2")):
        op, first, second = regs
        for one, two in ((0, 8), (8, 0), (0, 0), (0, 16), (3, 11)):
            yield (op, f"{op} {first}, {one}(a3); {op} {second}, {two}(a3)")
    for insn in ("ld a0, 0(a3); sd a0, 8(a3)", "sd a1, 0(a3); ld a0, 8(a3)",
                 "sd a1, 0(a3); ld a0, 0(a3)", "ld a0, 0(a3); ld a2, 0(a4)",
                 "ld a0, 0(a3); ld a2, 8(a3); ld a4, 16(a3); ld a5, 24(a3)",
                 "sd a1, 24(a3); sd a2, 16(a3); sd a1, 8(a3); sd a3, 0(a3)",
                 "addi a0, a1, 1; sd a0, 0(a3)", "addi a3, a3, 1; sd a3, 0(a3)",
                 "addi a0, a1, 1; sb a0, 0(a3)", "ld a0, 0(a3); addi a3, a3, 8",
                 "ld a3, 0(a3); addi a3, a3, 8", "sd a1, 0(a3); addi a3, a3, 8",
                 "add a3, a3, a4; ld a0, 0(a3)",
                 "add a3, a3, a4; lbu a0, 0(a3)",
                 "lbu a0, 0(a3); add a0, a0, a1",
                 "lbu a0, 0(a3); lbu a2, 1(a3)",
                 "lbu a3, 0(a3); add a0, a3, a1",
                 "sb a1, 0(a3); bne a1, a2, 1f; addi a4, a4, 1; 1:"):
        yield "sd" if "sd" in insn or "sb" in insn else "ld", insn


def pair_cases():
    """ The pairs of PAIRS, with nothing in common, and with the second reading
    or writing what the first wrote. """
    def insn(name, d, n, m):
        if name in LOADS:
            return f"{name} {d}, 0({'a5' if n == 'a5' else 'a3'})"
        if name in STORES:
            return f"{name} {n}, 0(a3)"
        operands = ([d, n, m] if name in RR else [d, n] if name in RX else
                    [d, n, "7"])
        return f"{mnemonic(name)} {', '.join(operands)}"

    for first, second in PAIRS:
        for one, two in ((("a0", "a1", "a2"), ("a4", "a2", "a1")),
                         (("a5", "a1", "a2"), ("a4", "a5", "a5")),
                         (("a5", "a1", "a2"), ("a5", "a1", "a5")),
                         (("a1", "a1", "a1"), ("a1", "a1", "a1"))):
            before = ""
            if second in LOADS and two[1] == "a5":
                # An address for the second
                before, one = "li a2, 8; ", (one[0], "a3", "a2")
            yield "INT", (before + insn(first, *one) + "; " +
                          insn(second, *two))


def fault_cases():
    """ Each is with the size of the memory it accesses, whether it stores, and
    whether it is one instruction. """
    for name, reg, size, store in memory_insns():
        yield f"{size}, {str(store).lower()}, true", f"{name} {reg}, 0(a3)"
        if reg == "a0":
            yield f"{size}, false, true", f"{name} a3, 0(a3)"
    for op, insns in two_cases():
        yield f"32, {str('s' in op).lower()}, false", insns


def program_cases():
    """ Random programs, whose instructions read what others wrote. """
    rng = random.Random(1)
    ints = list(int_insns())
    fps = [insn for insn, _ in fp_insns()]
    regs = ["a0", "a1", "a2", "a4", "a5", "s2", "s3", "zero"]

    def fill(insn):
        return insn.format(d=rng.choice(regs), n=rng.choice(regs),
                           m=rng.choice(regs))

    for _ in range(400):
        lines = []
        for _ in range(rng.randrange(5, 40)):
            what = rng.random()
            if what < 0.55:
                insn, _ = rng.choice(ints)
                lines.append(fill(insn))
            elif what < 0.65:
                d = rng.choice(regs[:-1])
                lines.append(f"lui {d}, {rng.randrange(1 << 20)}")
                lines.append(f"addi {rng.choice(regs[:-1])}, {d}, "
                             f"{rng.randrange(-2048, 2048)}")
            elif what < 0.8:
                name, reg, _, store = rng.choice(list(memory_insns()))
                if reg[0] == "a":
                    reg = rng.choice(regs)
                # An address within the memory: a3 keeps its start.
                lines.append(f"andi a7, {rng.choice(regs)}, 0x7f")
                lines.append("add a7, a7, a3")
                lines.append(f"{name} {reg}, {rng.randrange(-32, 32)}(a7)")
            elif what < 0.9:
                insn = rng.choice(fps)
                for old in ("fa3", "fa2", "fa1"):
                    insn = insn.replace(old, rng.choice(("fa0", "fa1", "fa2",
                                                         "fa3")))
                lines.append(insn)
            else:
                # Over the next instructions
                lines.append(f"{rng.choice(list(BRANCHES))} "
                             f"{rng.choice(regs)}, {rng.choice(regs)}, 1f")
                insn, _ = rng.choice(ints)
                lines.append(fill(insn))
                lines.append("1:")
        yield "PROGRAM", "; ".join(lines)


def write_cases(cases, out, rvc=False):
    def macros(case, name):
        # The test itself is built for any RV64GC.
        lines = [f"extern const char {name}[];",
                 'asm("    .text\\n"',
                 '    "    .option push\\n"',
                 '    "    .option arch, +zba, +zbb, +zbs, +zicond\\n"']
        if not rvc:
            lines.append('    "    .option norvc\\n"')
        if ".space" in case[1]:
            lines.append('    "    .balign 4096\\n"')
        insns = case[1].split("; ")
        if insns[0].startswith(".space"):
            lines.append(f'    "    {insns.pop(0)}\\n"')
        lines.append(f'    "    .balign 4\\n{name}:\\n"')
        lines += [f'    "    {insn}\\n"' for insn in insns]
        return [*lines, '    "    j rcg_leave\\n"',
                '    "    .option pop\\n");']

    rcg.write_cases(cases, out, "rcg_case_", macros,
                    lambda case, name: f'"{case[1][:60]}", {name}, {case[0]}')


def insn_cases():
    yield from int_cases()
    yield from pair_cases()
    yield from fp_cases()
    yield from memory_cases()


RISCV.tests = {
    "insns": lambda out: write_cases(insn_cases(), out),
    "branches": lambda out: write_cases(branch_cases(), out),
    "programs": lambda out: write_cases(program_cases(), out, rvc=True),
    "faults": lambda out: write_cases(fault_cases(), out),
}

if __name__ == "__main__":
    rcg.main(RISCV(), __doc__)
