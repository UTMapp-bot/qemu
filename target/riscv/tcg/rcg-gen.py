#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
""" RCG's gadget generator for RV64 guests.

RCG, the rich code generator, runs a guest instruction under TCTI as one
gadget that does the whole instruction, where TCG would run a gadget for
each of its TCG ops: see docs/devel/tcg-rcg.rst. The tables below list the
instructions there is a gadget for, and rcg.c.inc picks from them.

The options are those of every target's generator (see rcg.py).
"""

import functools
import os
import sys

# The source tree's root, three levels above this file.
SRC = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..")

# What the generators of all targets share. It is imported without leaving
# bytecode in the source tree.
sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(SRC, "tcg", "aarch64-tcti"))
import rcg  # noqa: E402
from rcg import A, ADDR, B, R, T, w  # noqa: E402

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
}
STORES = {"sb": 8, "sh": 16, "sw": 32, "sd": 64}


class Insn(rcg.Gadget):
    """ An instruction's gadget: body(g) writes it with the Body g. """

    body = None
    file = "int"

    def __init__(self, name, words, body, **kw):
        self.body = body
        self.file = kw.pop("file", "int")
        super().__init__(name, words, **kw)


class RISCVBody(rcg.Body):
    def store(self, *args, **kw):
        super().store(*args, **kw)
        # In a slow path, the ordered twin's barrier must also order the store
        # after loads: cputlb's helper does not, as Ztso is not the order it
        # knows, and some of TCG's loads have no barrier after them.
        assert not self.spec.ordered or "dmb ishst" in self.cold
        self.cold = ["dmb ish" if line == "dmb ishst" else line
                     for line in self.cold]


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


def branch_body(cond, zero):
    def body(g):
        g.read_env(A, "s1")
        if zero:
            g.emit(f"cmp {A}, #0")
        else:
            g.read_env(B, "s2")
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
        g.write_env(A, "d")
    return body


def store_body(width, align):
    def body(g):
        address(g)
        g.read_env(A, "s2", 64 if width == 64 else 32)
        g.store(A, ADDR, width, align=align)
    return body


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


class RISCV(rcg.Target):
    files = ("int", "mem")
    # imm is any 64 bits, and ofs the displacement of a load or a store.
    word_names = ("d", "s1", "s2", "ofs", "imm", "flags", "cs_base",
                  *rcg.LOOKUP_WORDS)
    narrow = ("d", "s1", "s2", "ofs")
    body_class = RISCVBody
    operands = {
        "pc": "offsetof(CPURISCVState, pc)",
        **rcg.LOOKUP_OPERANDS,
    }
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

    def file(self, spec):
        return spec.file

    def write(self, g):
        g.spec.body(g)


if __name__ == "__main__":
    rcg.main(RISCV(), __doc__)
