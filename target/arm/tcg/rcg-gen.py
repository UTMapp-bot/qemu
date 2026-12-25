#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
""" RCG's gadget generator for AArch64 guests.

RCG, the rich code generator, runs a guest instruction under TCTI as one
gadget that does the whole instruction, where TCG would run a gadget for
each of its TCG ops: see docs/devel/tcg-rcg.rst. The tables below list the
instructions there is a gadget for, and rcg.c.inc picks from them.

The guest's instruction set is the host's, so a body is most often the same
instruction, with its operands loaded from env and its result stored there.
What differs is where the state is: the guest's flags are four words in env,
its FPSR and FPCR are fields there, and its memory is behind a TLB.

- Integer, branch, load and store gadgets have a name, and a place in one of
  the arrays that the translator picks from (Insn.array).
- Advanced SIMD and floating-point gadgets are found by the encoding of the
  guest's instruction (Simd): the same word, with the registers replaced, is
  what the gadget runs. So there is no list of which gadget stands for which
  instruction that could be wrong, and an encoding that is not in the tables
  is left to TCG.

The options are those of every target's generator (see rcg.py).
"""

import os
import sys

# The source tree's root, three levels above this file.
SRC = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..")

# What the generators of all targets share. It is imported without leaving
# bytecode in the source tree.
sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(SRC, "tcg", "aarch64-tcti"))
import rcg  # noqa: E402
from rcg import A, ADDR, ARM_INVERT, B, R, T, w  # noqa: E402

# Scratch registers of a body beyond those of rcg.py. Gadgets that access guest
# memory must not have values in S1 and S2 across the access.
S1, S2, S3 = "x24", "x26", "x13"


#
# The tables: what there is a gadget for.
#

# The operand widths of integer instructions, by the encoding's sf.
WIDTHS = (32, 64)

# The conditions, as the instructions encode them. The last two are always
# true, and the translator does without a gadget for them.
CONDS = ("eq", "ne", "cs", "cc", "mi", "pl", "vs", "vc",
         "hi", "ls", "ge", "lt", "gt", "le")


class Alu:
    """ An operation of two operands: the host's instruction, how it sets the
    guest's flags (None, "arith" or "logic"), whether it writes a register,
    and what second operands it has a gadget for: an immediate ("i"), a
    register, as it is or shifted ("r"), and an extended register ("x"). """

    def __init__(self, name, a64, flags=None, writes=True, forms="ir"):
        self.name = name
        self.a64 = a64
        self.flags = flags
        self.writes = writes
        self.forms = forms
        # An immediate of ADD and its like has 24 bits.
        self.imm = "imm" if "add" in a64 or a64 in ("subs", "cmn", "cmp") \
            else "imm64"


# SUB of an immediate is ADD of its negative. CMP, CMN and TST are what SUBS,
# ADDS and ANDS are without a destination.
ALU_OPS = (
    Alu("add", "add", forms="irx"),
    Alu("sub", "sub", forms="rx"),
    Alu("adds", "adds", "arith", forms="irx"),
    Alu("subs", "subs", "arith", forms="irx"),
    Alu("cmn", "cmn", "arith", False, forms="irx"),
    Alu("cmp", "cmp", "arith", False, forms="irx"),
    Alu("and", "and"),
    Alu("orr", "orr"),
    Alu("eor", "eor"),
    Alu("ands", "ands", "logic"),
    Alu("tst", "tst", "logic", False),
    Alu("bic", "bic", forms="r"),
    Alu("orn", "orn", forms="r"),
    Alu("eon", "eon", forms="r"),
    Alu("bics", "bics", "logic", forms="r"),
)

# The shifts of a register operand, by the encoding, after none. Only the
# logical operations have ROR.
SHIFTS = ("", "lsl", "lsr", "asr", "ror")

# The extensions of a register operand, by the encoding, with what does it.
# UXTX and SXTX, and UXTW and SXTW of a 32-bit operation, are LSL.
EXTENDS = {
    0: ("uxtb", "and {x}, {x}, #0xff"),
    1: ("uxth", "and {x}, {x}, #0xffff"),
    2: ("uxtw", "mov {w}, {w}"),
    4: ("sxtb", "sxtb {x}, {w}"),
    5: ("sxth", "sxth {x}, {w}"),
    6: ("sxtw", "sxtw {x}, {w}"),
}

# Operations of two registers with nothing else to them, at both widths.
RRR_OPS = ("mul", "udiv", "sdiv", "lslv", "lsrv", "asrv", "rorv")
# The same for one register.
RR_OPS = ("rbit", "rev16", "clz", "cls")
# Multiplications of 32 bits to 64, by whether an addend follows.
MULL_OPS = ("smull", "umull", "smulh", "umulh")
MADDL_OPS = ("smaddl", "umaddl", "smsubl", "umsubl")
ADC_OPS = ("adc", "sbc", "adcs", "sbcs")
CSEL_OPS = ("csel", "csinc", "csinv", "csneg")

# What a CMP or TST with one of these operands can be joined with: B.cond.
FUSED = (("cmp", "i"), ("cmp", "r"), ("tst", "i"), ("tst", "r"),
         ("subs", "i"), ("cmn", "i"))


class Load:
    """ A load to a general register: its width, whether it extends the sign,
    and to how many bits. """

    def __init__(self, name, width, signed=False, to=64):
        self.name = name
        self.width = width
        self.signed = signed
        self.to = to


LOADS = (
    Load("ldrb", 8), Load("ldrh", 16), Load("ldr32", 32), Load("ldr64", 64),
    Load("ldrsb64", 8, True), Load("ldrsh64", 16, True),
    Load("ldrsw64", 32, True),
    Load("ldrsb32", 8, True, 32), Load("ldrsh32", 16, True, 32),
)
STORES = {"strb": 8, "strh": 16, "str32": 32, "str64": 64}

# The atomic operations of FEAT_LSE, but the minima and maxima, which are rare:
# the instruction that does each, and what cputlb calls it. LDCLR's operand is
# inverted for cputlb.
ATOMICS = (("ldadd", "add", "fetch_add"), ("ldclr", "bic", "fetch_and"),
           ("ldeor", "eor", "fetch_xor"), ("ldset", "orr", "fetch_or"),
           ("swp", None, "xchg"))

# The addressing modes: base plus immediate, and writing the base back after
# or before the access; then base plus index, the index 64 bits or extended
# from 32, as it is or shifted by the access's size.
MODES_IMM = ("i", "post", "pre")
MODES_REG = {
    "x": None, "uw": "uxtw", "sw": "sxtw",
}
MODES = (*MODES_IMM, *(m + s for m in MODES_REG for s in ("", "s")))


#
# What the gadgets do.
#

class Insn(rcg.Gadget):
    """ A gadget with the function that writes its body, and the place it has
    in an array that the translator picks from: the array's name and the
    index. """

    def __init__(self, name, words, body, array=None, index=(), file="int",
                 **kw):
        super().__init__(name, words, **kw)
        self.body = body
        self.array = array
        self.index = index if isinstance(index, tuple) else (index,)
        self.file = file


def view(reg, bits):
    """ A general register's name at bits. """
    return reg if bits == 64 else w(reg)


class Body(rcg.Body):
    """ A body, with what those of AArch64 have in common. """

    helper_prefix = "target_arm_"

    def sum(self, dest, word, imm):
        self.read_env(dest, word)
        self.emit(f"add {dest}, {dest}, {self.word(imm)}")
        self.define(dest)

    def flags(self, kind, bits, result=R):
        """ The guest's flags from the host's, which an operation of bits
        bits that sets them has just left, with its result. Keeps the
        host's. """
        cf, vf, nf, zf = map(w, (S3, S1, S2, T))
        if kind == "arith":
            self.emit(f"cset {cf}, cs", f"csetm {vf}, vs")
        else:
            cf = vf = "wzr"
        if bits == 32:
            nf = zf = w(result)
        else:
            self.emit(f"lsr {S2}, {result}, #32", f"cset {zf}, ne")
        self.emit(*self.store_flags(cf, vf, nf, zf))

    def store_flags(self, cf, vf, nf, zf):
        """ The lines that store the guest's flags: NF and VF are bit 31 of
        theirs, CF is 0 or 1, and ZF is 0 for Z. Uses X11, which holds no word
        in a gadget with fewer than 7. """
        return [f"add x11, {self.env}, %[cf]", f"stp {cf}, {vf}, [x11]",
                f"stp {nf}, {zf}, [x11, #8]"]

    def cond(self, cond):
        """ Sets the host's flags from the guest's, and returns the condition
        of the host that then says whether the guest's cond holds. """
        a, b, c = map(w, (T, S3, S1))
        env = self.env
        kind, invert = CONDS[CONDS.index(cond) & ~1], cond in CONDS[1::2]
        if kind in ("eq", "cs", "mi", "vs"):
            field = {"eq": "zf", "cs": "cf", "mi": "nf", "vs": "vf"}[kind]
            holds = {"eq": "eq", "cs": "ne", "mi": "mi", "vs": "mi"}[kind]
            self.emit(f"ldr {a}, [{env}, %[{field}]]", f"cmp {a}, #0")
        elif kind == "hi":
            holds = "ne"
            self.emit(f"ldr {a}, [{env}, %[cf]]",
                      f"ldr {b}, [{env}, %[zf]]",
                      f"cmp {a}, #0",
                      # Z set, if C is clear.
                      f"ccmp {b}, #0, #4, ne")
        else:
            holds = "pl"
            self.emit(f"ldr {a}, [{env}, %[nf]]",
                      f"ldr {b}, [{env}, %[vf]]")
            if kind == "gt":
                self.emit(f"ldr {c}, [{env}, %[zf]]")
            self.emit(f"eor {a}, {a}, {b}")
            if kind == "gt":
                # N set, if Z is.
                self.emit(f"cmp {c}, #0", f"ccmp {a}, #0, #8, ne")
            else:
                self.emit(f"cmp {a}, #0")
        return ARM_INVERT[holds] if invert else holds


def alu_body(op, bits, form, how=None, cond=None):
    """ op of n and an immediate, or m, which how shifts or extends. With
    cond, then a branch if that holds. """
    def body(g):
        a, b, r = (view(reg, bits) for reg in (A, B, R))
        g.read_env(A, "n", bits)
        if form == "i":
            b = view(g.word(op.imm), bits)
        else:
            g.read_env(B, "m", bits)
            if form == "x":
                g.emit(EXTENDS[how][1].format(x=B, w=w(B)))
            if how is not None and how != "":
                shift = "lsl" if form == "x" else how
                g.emit(f"{shift} {b}, {b}, {view(g.word('sh'), bits)}")
        name = op.a64
        if op.writes or op.flags:
            # CMP, CMN and TST too: their result has the flags.
            name = {"cmp": "subs", "cmn": "adds", "tst": "ands"}.get(name, name)
        g.emit(f"{name} {r}, {a}, {b}")
        if op.writes:
            g.write_env(R, "d")
        if op.flags:
            g.flags(op.flags, bits)
        if cond:
            g.branch(cond)
    return body


def alu_words(op, form, how):
    return [*(["d"] if op.writes else []), "n",
            op.imm if form == "i" else "m",
            *(["sh"] if how not in (None, "") else [])]


def alu_gadgets():
    for i, op in enumerate(ALU_OPS):
        for sf, bits in enumerate(WIDTHS):
            if "i" in op.forms:
                yield Insn(f"{op.name}i{bits}", alu_words(op, "i", None),
                           alu_body(op, bits, "i"), "alu_i", (i, sf))
            for j, shift in enumerate(SHIFTS):
                if shift == "ror" and "x" in op.forms:
                    continue
                name = f"{op.name}{bits}" + (f"_{shift}" if shift else "")
                yield Insn(name, alu_words(op, "r", shift),
                           alu_body(op, bits, "r", shift), "alu_r", (i, sf, j))
            if "x" not in op.forms:
                continue
            for ext, (name, _) in EXTENDS.items():
                if bits == 32 and name.endswith("w"):
                    continue
                yield Insn(f"{op.name}{bits}_{name}", alu_words(op, "x", ext),
                           alu_body(op, bits, "x", ext), "alu_x", (i, sf, ext))


def simple(insn, words, bits=64, flags=None, carry=False):
    """ A body that loads the words but the first, d, into A, B and R, runs
    insn, with {d} and the inputs' names in it, and stores the result.
    immediate words are for insn to take from their registers. """
    def body(g):
        regs = dict(zip(("n", "m", "a"), (A, B, R)))
        names = {"d": view(R, bits), "wd": w(R)}
        for word in words[1:]:
            if word in regs:
                g.read_env(regs[word], word, bits)
                names[word] = view(regs[word], bits)
                names["w" + word] = w(regs[word])
            else:
                names[word] = view(g.word(word), bits)
        if carry:
            g.emit(f"ldr {w(T)}, [{g.env}, %[cf]]", f"cmp {w(T)}, #1")
        for line in [insn] if isinstance(insn, str) else insn:
            g.emit(line.format(**names))
        g.write_env(R, "d")
        if flags:
            g.flags(flags, bits)
    return body


def integer_gadgets():
    yield from alu_gadgets()

    def insn(name, words, text, bits=64, **kw):
        return Insn(name, words, simple(text, words, bits, **kw))

    rrr, rrrr = ["d", "n", "m"], ["d", "n", "m", "a"]
    for sf, bits in enumerate(WIDTHS):
        def both(op, words, text, array=None, index=(), bits=bits, sf=sf,
                 **kw):
            return Insn(f"{op}{bits}", words, simple(text, words, bits, **kw),
                        array or op, (*index, sf))

        for i, op in enumerate(RRR_OPS):
            yield both(op, rrr, f"{op} {{d}}, {{n}}, {{m}}", "rrr", (i,))
        for i, op in enumerate(RR_OPS):
            yield both(op, ["d", "n"], f"{op} {{d}}, {{n}}", "rr", (i,))
        for op in ("madd", "msub"):
            yield both(op, rrrr, f"{op} {{d}}, {{n}}, {{m}}, {{a}}")
        for i, op in enumerate(ADC_OPS):
            yield both(op, rrr, f"{op} {{d}}, {{n}}, {{m}}", "adc", (i,),
                       carry=True, flags="arith" if op.endswith("s") else None)
        yield both("mov", ["d", "n"], "mov {d}, {n}")
        # LSL, LSR, ASR and ROR by an immediate, then the bitfields that are
        # not one of these: UBFM and BFM rotate the field into place and
        # mask it, and SBFM shifts it up and back down.
        for i, op in enumerate(SHIFTS[1:]):
            yield both(f"{op}_i", ["d", "n", "sh"],
                       f"{op} {{d}}, {{n}}, {{sh}}", "shift_i", (i,))
        yield both("ubfm", ["d", "n", "sh", "mask"],
                   ["ror {d}, {n}, {sh}", "and {d}, {d}, {mask}"])
        yield both("sbfm", ["d", "n", "sh", "imm"],
                   ["lsl {d}, {n}, {sh}", "asr {d}, {d}, {imm}"])
        yield Insn(f"bfm{bits}", ["d", "n", "sh", "mask"], bfm_body(bits),
                   "bfm", sf)
        # EXTR of two registers, by the shifts of each.
        yield both("extr", ["d", "n", "m", "sh", "imm"],
                   ["lsr {m}, {m}, {sh}", "lsl {n}, {n}, {imm}",
                    "orr {d}, {n}, {m}"])
    for i, op in enumerate(MULL_OPS):
        inputs = "{n}, {m}" if op.endswith("h") else "{wn}, {wm}"
        yield Insn(op, rrr, simple(f"{op} {{d}}, {inputs}", rrr), "mull", i)
    for i, op in enumerate(MADDL_OPS):
        yield Insn(op, rrrr, simple(f"{op} {{d}}, {{wn}}, {{wm}}, {{a}}", rrrr),
                   "maddl", i)
    # REV of 32 bits, of each half of 64, and of 64.
    for i, (name, text, bits) in enumerate((("rev32", "rev {d}, {n}", 32),
                                            ("rev32_64", "rev32 {d}, {n}", 64),
                                            ("rev64", "rev {d}, {n}", 64))):
        yield Insn(name, ["d", "n"], simple(text, ["d", "n"], bits), "rev", i)
    for i, (op, text) in enumerate((("sxtb", "sxtb {d}, {wn}"),
                                    ("sxth", "sxth {d}, {wn}"),
                                    ("sxtw", "sxtw {d}, {wn}"))):
        yield Insn(op, ["d", "n"], simple(text, ["d", "n"]), "sxt", i)
    yield Insn("movi", ["d", "imm64"],
               lambda g: g.write_env(g.word("imm64"), "d"))
    # MOVK: keeps what mask has, and sets imm64.
    yield insn("movk", ["d", "n", "mask", "imm64"],
               ["and {d}, {n}, {mask}", "orr {d}, {d}, {imm64}"])
    yield Insn("adr", ["d", "imm64"], adr_body)


def bfm_body(bits):
    def body(g):
        d, n, sh, mask = (view(r, bits) for r in (R, A, g.word("sh"),
                                                  g.word("mask")))
        g.read_env(A, "n", bits)
        g.read_env(R, "d", bits)
        g.emit(f"ror {n}, {n}, {sh}", f"and {n}, {n}, {mask}",
               f"bic {d}, {d}, {mask}", f"orr {d}, {d}, {n}")
        g.write_env(R, "d")
    return body


def adr_body(g):
    # The pc in env plus a displacement, as CF_PCREL has it.
    g.read_env(A, "%[pc]")
    g.emit(f"add {R}, {A}, {g.word('imm64')}")
    g.write_env(R, "d")


def csel_body(op, bits, cond):
    def body(g):
        g.read_env(A, "n", bits)
        g.read_env(B, "m", bits)
        holds = g.cond(cond)
        g.emit(f"{op} {view(R, bits)}, {view(A, bits)}, {view(B, bits)}, "
               f"{holds}")
        g.write_env(R, "d")
    return body


def cset_body(op, cond):
    def body(g):
        holds = g.cond(cond)
        g.emit(f"{op} {R}, {holds}")
        g.write_env(R, "d")
    return body


def nzcv_flags(g, nzcv):
    """ The lines that store the guest's flags from a word that has them as
    NZCV does. """
    cf, vf, zf = map(w, (S3, S1, S2))
    return [f"ubfx {cf}, {w(nzcv)}, #29, #1", f"lsl {vf}, {w(nzcv)}, #3",
            # Not Z.
            f"mvn {zf}, {w(nzcv)}", f"and {zf}, {zf}, #0x40000000",
            *g.store_flags(cf, vf, w(nzcv), zf)]


def ccmp_body(op, bits, form, cond):
    def body(g):
        g.read_env(A, "n", bits)
        b = view(B, bits)
        if form == "i":
            b = view(g.word("imm"), bits)
        else:
            g.read_env(B, "m", bits)
        g.emit(f"{op} {view(A, bits)}, {b}", f"mrs {R}, nzcv")
        holds = g.cond(cond)
        g.emit(f"csel {R}, {R}, {g.word('nzcv')}, {holds}")
        g.emit(*nzcv_flags(g, R))
    return body


def cond_gadgets():
    for c, cond in enumerate(CONDS):
        yield Insn(f"b_{cond}", [], lambda g, cond=cond: g.branch(g.cond(cond)),
                   "bcond", c, "cond", branches=True)
        # CSINC and CSINV of zeros, with the condition as those have it.
        for i, op in enumerate(("cset", "csetm")):
            yield Insn(f"{op}_{cond}", ["d"], cset_body(op, ARM_INVERT[cond]),
                       "cset", (i, c), "cond")
        for sf, bits in enumerate(WIDTHS):
            for i, op in enumerate(CSEL_OPS):
                yield Insn(f"{op}{bits}_{cond}", ["d", "n", "m"],
                           csel_body(op, bits, cond), "csel", (i, sf, c),
                           "cond")
            for i, op in enumerate(("cmn", "cmp")):
                for j, form in enumerate(("r", "i")):
                    yield Insn(f"cc{op[1:]}{form}{bits}_{cond}",
                               ["n", "imm" if form == "i" else "m", "nzcv"],
                               ccmp_body(op, bits, form, cond), "ccmp",
                               (i, j, sf, c), "cond")


def branch_gadgets():
    for sf, bits in enumerate(WIDTHS):
        for nz, op in enumerate(("cbz", "cbnz")):
            def cb(g, bits=bits, nz=nz):
                g.read_env(A, "n", bits)
                g.emit(f"cmp {view(A, bits)}, #0")
                g.branch("ne" if nz else "eq")
            yield Insn(f"{op}{bits}", ["n"], cb, "cbz", (sf, nz),
                       branches=True)
    for nz, op in enumerate(("tbz", "tbnz")):
        def tb(g, nz=nz):
            g.read_env(A, "n")
            g.emit(f"tst {A}, {g.word('mask')}")
            g.branch("ne" if nz else "eq")
        yield Insn(op, ["n", "mask"], tb, "tbz", nz, branches=True)
    # BR and BLR, by what is done about the top byte of the address (see
    # gen_top_byte_ignore()): nothing; with an EL0, ignored if bit 55 is
    # clear, if it is set, or always; and without, always zero.
    for tbi, lines in enumerate((
            (), (f"sbfx {B}, {A}, #0, #56", f"and {A}, {A}, {B}"),
            (f"sbfx {B}, {A}, #0, #56", f"orr {A}, {A}, {B}"),
            (f"sbfx {A}, {A}, #0, #56",), (f"ubfx {A}, {A}, #0, #56",))):
        def br(g, lines=lines):
            g.read_env(A, "n")
            if "d" in g.spec.words:
                g.read_env(R, "%[pc]")
                g.emit(f"add {R}, {R}, {g.word('imm')}")
                g.write_env(R, "d")
            g.emit(*lines)
            g.write_env(A, "%[pc]")
        yield Insn(f"br_tbi{tbi}", ["n"], br, "br", (0, tbi))
        yield Insn(f"blr_tbi{tbi}", ["n", "d", "imm"], br, "br", (1, tbi))


def fused_gadgets(setters):
    """ A comparison and the B.cond after it. """
    for i, (name, form) in enumerate(FUSED):
        op = next(op for op in ALU_OPS if op.name == name)
        for sf, bits in enumerate(WIDTHS):
            first = setters[f"{name}{'i' if form == 'i' else ''}{bits}"]
            for c, cond in enumerate(CONDS):
                yield Insn(f"{first.name}_b_{cond}", [*first.words],
                           alu_body(op, bits, form,
                                    None if form == "i" else "", cond),
                           "fused", (i * 2 + sf, c), "cond", first=first,
                           branches=True)


def address(g, mode, width):
    """ ADDR = the address of an access of width bits. """
    if mode in ("i", "pre"):
        g.sum(ADDR, "n", "imm")
        return
    g.read_env(ADDR, "n")
    if mode == "post":
        return
    ext = MODES_REG[mode.rstrip("s") if mode != "sw" else mode]
    scale = {8: 0, 16: 1, 32: 2, 64: 3, 128: 4}[width]
    shift = scale if mode.endswith("s") else 0
    g.read_env(B, "m")
    if ext:
        g.emit(f"add {ADDR}, {ADDR}, {w(B)}, {ext} #{shift}")
    else:
        g.emit(f"add {ADDR}, {ADDR}, {B}, lsl #{shift}")


def write_back(g, mode):
    if mode == "post":
        g.emit(f"add {ADDR}, {ADDR}, {g.word('imm')}")
    if mode in ("pre", "post"):
        g.write_env(ADDR, "n")


def has_mode(width, mode):
    """ Whether accesses of width bits have mode: a shift by 0 is no shift. """
    return width > 8 or mode not in ("xs", "uws", "sws")


def mem_words(mode, *regs):
    return [*regs, "n", "imm" if mode in MODES_IMM else "m", "oi", "tlb"]


def load_body(op, mode, align=False):
    def body(g):
        address(g, mode, op.width)
        g.load(A, ADDR, op.width, signed=op.signed, align=align)
        if op.signed and op.to == 32:
            g.emit(f"mov {w(A)}, {w(A)}")
        g.write_env(A, "d")
        write_back(g, mode)
    return body


def store_body(width, mode, align=False):
    def body(g):
        address(g, mode, width)
        g.read_env(A, "d", 64 if width == 64 else 32)
        g.store(A, ADDR, width, align=align)
        write_back(g, mode)
    return body


def atomic_access(g, helper, width, args, attempt):
    """ An atomic operation on the width bits at ADDR, whose old value goes
    to R. attempt(old, at, status) are the lines that try it once at the host
    address in at, with the host's exclusives: old and status are free, and
    status is to be 0 if it was done. A miss, or a misaligned address, calls
    cputlb's helper, with the registers args after the address.

    The host's own atomic instructions would not be on every host. """
    out, at, status, size = rcg.OUT, S3, S2, width // 8
    miss, join = g._labels()
    again, _ = g._labels()
    g._check_alignment(ADDR, size, True, miss)
    # The page may have to be readable, or have a watchpoint for one of the
    # two.
    for write in (False, True):
        g.emit(*rcg.tcti_memory.create_tlb_fastpath(
            is_write=write, size=size, addr=ADDR, miss_label=miss, env=g.env,
            tlb=g.word("tlb"),
            cmp_operand="tlb_cmp_write" if write else "tlb_cmp_read"))
    g.emit(
        f"add {at}, {out}, {ADDR}", f"{again}:",
        *attempt(view(R, 64 if width == 64 else 32), at, w(status)),
        f"cbnz {w(status)}, {again}b", f"{join}:")
    save, restore = g._save_live([R])
    suffix = {8: "b", 16: "w_le", 32: "l_le", 64: "q_le"}[width]
    # The arguments' registers are A and B, which are X1 and X2.
    moves = [f"mov x{2 + i}, {arg}" for i, arg in enumerate(args)]
    g.cold += [f"{miss}:", f"mov {out}, {ADDR}", *save, *reversed(moves),
               g._memop().format(f"x{2 + len(args)}"),
               f"mov x{3 + len(args)}, {g.h.retaddr}", f"mov x0, {g.env}",
               f"mov x1, {out}", f"bl _cpu_atomic_{helper}{suffix}_mmu",
               f"mov {out}, x0", *restore,
               # What is above the width is not defined.
               {8: f"and {w(R)}, {w(out)}, #0xff",
                16: f"and {w(R)}, {w(out)}, #0xffff",
                32: f"mov {w(R)}, {w(out)}", 64: f"mov {R}, {out}"}[width],
               f"b {join}b"]


def exclusive(width):
    """ The host's exclusive load and store of width bits. """
    suffix = {8: "b", 16: "h"}.get(width, "")
    return "ldaxr" + suffix, "stlxr" + suffix


def atomic_body(op, helper, width, serial):
    ldaxr, stlxr = exclusive(width)
    bits = 64 if width == 64 else 32

    def body(g):
        a, new = view(A, bits), view(T, bits)
        g.read_env(ADDR, "n")
        g.read_env(A, "a", bits)
        if serial:
            g.load(R, ADDR, width, align=True)
            if op:
                g.emit(f"{op} {new}, {view(R, bits)}, {a}")
            g.store(T if op else A, ADDR, width, align=True)
            g.write_env(R, "d")
            return
        arg = A
        if op == "bic":
            arg = B
            g.emit(f"mvn {B}, {A}")
            g.define(B)
        atomic_access(g, helper, width, [arg], lambda old, at, status: [
            f"{ldaxr} {old}, [{at}]",
            *([f"{op} {new}, {old}, {a}"] if op else []),
            f"{stlxr} {status}, {new if op else a}, [{at}]"])
        g.write_env(R, "d")
    return body


def compare_and_swap(g, width, serial):
    """ R = the width bits of memory at ADDR, and if they are B, stores A
    there. """
    ldaxr, stlxr = exclusive(width)
    bits = 64 if width == 64 else 32
    a, b = view(A, bits), view(B, bits)
    if serial:
        # As TCG does, this stores what was there if it differs.
        old = view(R, bits)
        g.load(R, ADDR, width, align=True)
        g.emit(f"cmp {old}, {b}", f"csel {view(T, bits)}, {a}, {old}, eq")
        g.store(T, ADDR, width, align=True)
        return
    atomic_access(g, "cmpxchg", width, [B, A], lambda old, at, status: [
        f"{ldaxr} {old}, [{at}]",
        # If it differs, it is done.
        f"mov {status}, #0",
        f"cmp {old}, {b}",
        f"b.ne #8",
        f"{stlxr} {status}, {a}, [{at}]"])


def cas_body(width, serial):
    bits = 64 if width == 64 else 32

    def body(g):
        g.read_env(ADDR, "n")
        g.read_env(A, "a", bits)
        g.read_env(B, "d", bits)
        if width < 32:
            g.emit(f"and {w(B)}, {w(B)}, #{(1 << width) - 1:#x}")
        compare_and_swap(g, width, serial)
        g.write_env(R, "d")
    return body


def ldxr_body(width):
    # gen_load_exclusive() for one register.
    def body(g):
        g.read_env(ADDR, "n")
        g.load(A, ADDR, width, align=True)
        g.write_env(A, "%[exclusive_val]")
        g.write_env(A, "d")
        g.write_env(ADDR, "%[exclusive_addr]")
    return body


def stxr_body(width, serial):
    # gen_store_exclusive() for one register: d is the status.
    bits = 64 if width == 64 else 32

    def body(g):
        fails, done = g._labels()
        g.read_env(ADDR, "n")
        g.read_env(T, "%[exclusive_addr]")
        g.emit(f"cmp {ADDR}, {T}", f"b.ne {fails}f")
        g.read_env(A, "a", bits)
        g.read_env(B, "%[exclusive_val]")
        compare_and_swap(g, width, serial)
        g.emit(f"cmp {view(R, bits)}, {view(B, bits)}",
               f"b.ne {fails}f",
               f"str xzr, [{g.env}, {g.word('d')}]",
               f"{done}:",
               f"mov {A}, #-1")
        g.write_env(A, "%[exclusive_addr]")
        g.cold += [f"{fails}:", f"mov {w(A)}, #1",
                   f"str {A}, [{g.env}, {g.word('d')}]",
                   # Too far for one offset.
                   f"add {B}, {g.env}, %[event_register_hi], lsl #12",
                   f"strb {w(A)}, [{B}, %[event_register_lo]]",
                   f"b {done}b"]
    return body


def atomic_gadgets():
    words = ["d", "a", "n", "oi", "tlb"]
    for size, width in enumerate((8, 16, 32, 64)):
        yield Insn(f"ldxr{width}", ["d", "n", "oi", "tlb"], ldxr_body(width),
                   "ldxr", size, "atomic", loads=True)
        # Those for code that runs while no other CPU does are a load and a
        # store: cputlb has no atomic operations then.
        for parallel, suffix in enumerate(("_serial", "")):
            serial = not parallel
            yield Insn(f"stxr{width}{suffix}", words, stxr_body(width, serial),
                       "stxr", (parallel, size), "atomic", loads=True,
                       stores=True)
            yield Insn(f"cas{width}{suffix}", words, cas_body(width, serial),
                       "cas", (parallel, size), "atomic", loads=True,
                       stores=True)
            for i, (name, op, helper) in enumerate(ATOMICS):
                yield Insn(f"{name}{width}{suffix}", words,
                           atomic_body(op, helper, width, serial), "atomic",
                           (parallel, i, size), "atomic", loads=True,
                           stores=True)


def pair_body(kind, store, mode):
    """ LDP, LDPSW and STP of general registers. Two of 32 bits are one
    access of 64. """
    def body(g):
        address(g, mode, 64)
        if store:
            g.read_env(A, "d", 64 if kind == "64" else 32)
            g.read_env(B, "d2")
            if kind == "64":
                g.store128(A, B, ADDR, False)
            else:
                g.emit(f"orr {A}, {A}, {B}, lsl #32")
                g.store(A, ADDR, 64)
        elif kind == "64":
            g.load128(A, B, ADDR, False)
            g.write_env(A, "d")
            g.write_env(B, "d2")
        else:
            g.load(A, ADDR, 64)
            g.emit(*((f"asr {B}, {A}, #32", f"sxtw {A}, {w(A)}")
                     if kind == "sw" else
                     (f"lsr {B}, {A}, #32", f"mov {w(A)}, {w(A)}")))
            g.write_env(A, "d")
            g.write_env(B, "d2")
        write_back(g, mode)
    return body


def memory_gadgets():
    for m, mode in enumerate(MODES):
        for i, op in enumerate(LOADS):
            if has_mode(op.width, mode):
                yield Insn(f"{op.name}_{mode}", mem_words(mode, "d"),
                           load_body(op, mode), "load", (i, m), "load",
                           loads=True)
        for i, (op, width) in enumerate(STORES.items()):
            if has_mode(width, mode):
                yield Insn(f"{op}_{mode}", mem_words(mode, "d"),
                           store_body(width, mode), "store", (i, m), "store",
                           stores=True)
    for m, mode in enumerate(MODES_IMM):
        words = mem_words(mode, "d", "d2")
        for i, kind in enumerate(("32", "64", "sw")):
            yield Insn(f"ldp{kind}_{mode}", words, pair_body(kind, False, mode),
                       "ldp", (i, m), "load", loads=True)
            if kind != "sw":
                yield Insn(f"stp{kind}_{mode}", words,
                           pair_body(kind, True, mode), "stp", (i, m), "store",
                           stores=True)
    # LDAR, STLR and their like, whose addresses must be aligned. The
    # translator has the barriers.
    for i, width in enumerate((16, 32, 64)):
        yield Insn(f"ldar{width}", mem_words("i", "d"),
                   load_body(Load("", width), "i", True), "ldar", i, "load",
                   loads=True)
        yield Insn(f"stlr{width}", mem_words("i", "d"),
                   store_body(width, "i", True), "stlr", i, "store",
                   stores=True)


#
# Advanced SIMD and floating point.
#

# The register fields of the encodings, and those of other operands.
RD, RN, RA, RM = 0x1f, 0x1f << 5, 0x1f << 10, 0x1f << 16

# What the entry in the translator's table says of a gadget: see rcg.c.inc.
SIMD_FP = "RCG_SIMD_FP"                 # depends on FPCR
SIMD_CRYPTO = "RCG_SIMD_CRYPTO"         # only if the host has the extensions
SIMD_RIGHT = "RCG_SIMD_RIGHT"           # a shift to the right
SIMD_FLAGS_IN = "RCG_SIMD_FLAGS_IN"     # reads the guest's flags
SIMD_FLAGS_OUT = "RCG_SIMD_FLAGS_OUT"   # writes them

# The numbers of the V registers that hold a body's operands and result; X1
# (A) and X3 (R) are the general ones.
VN, VM, VD, VA = 0, 1, 2, 3


class Simd(rcg.Gadget):
    """ A gadget for the encodings that are key in the bits that are not in
    free, which are those of the registers and immediates.

    insn is the instruction that the gadget runs, if it is not the guest's
    with other registers. words says what the operands are, and body what to
    do. """

    def __init__(self, name, key, free, words, body, flags=(), file="simd"):
        super().__init__(name, words)
        assert not key & free, name
        self.key = key
        self.mask = 0xffffffff & ~free
        self.body = body
        self.flags = flags
        self.file = file


def arrangement(size, q):
    """ The arrangement of size and Q as vectors of 64 or 128 bits. """
    return ("8b", "4h", "2s", "1d", "16b", "8h", "4s", "2d")[size + 4 * q]


def inst(key, d=VD, n=VN, m=None, a=None, xd=None, xn=None):
    """ The instruction of an encoding, with these registers, and what it
    writes and reads for the generator's checks: V registers, but for xd and
    xn. d is None if it writes only the flags. """
    code = key | (xd if xd else d or 0) | (xn if xn else n) << 5
    code |= (m or 0) << 16 | (a or 0) << 10
    writes = f"x{xd}" if xd else "" if d is None else f"q{d}"
    reads = [f"x{xn}" if xn else f"q{n}"]
    reads += [f"q{r}" for r in (m, a) if r is not None]
    return f".inst {code:#010x} // {writes} = {', '.join(reads)}"


def v_inputs(g, reads_d=False):
    """ Loads the V registers that the words name. """
    for word, n in (("n", VN), ("m", VM), ("a", VA)):
        if word in g.spec.words:
            g.emit(f"ldr q{n}, [{g.env}, {g.word(word)}]")
    if reads_d:
        g.emit(f"ldr q{VD}, [{g.env}, {g.word('d')}]")


def v_output(g):
    g.emit(f"str q{VD}, [{g.env}, {g.word('d')}]")


def v_body(lines, reads_d=False, inputs=v_inputs):
    """ A body that only runs lines. """
    def body(g):
        inputs(g, reads_d)
        g.emit(*lines)
        v_output(g)
    return body


def qc_body(lines, reads_d=False, inputs=v_inputs, before=()):
    """ A body of an instruction that may saturate, and then sets the guest's
    FPSR.QC, in env, with the lines of before that prepare its operands. The
    host's says so, but it may have been set by something else before: if it is
    set, it is cleared and the instruction run once more. """
    def body(g):
        slow, join = g._labels()
        inputs(g, reads_d)
        g.emit(*before, *lines, f"mrs {T}, fpsr",
               f"tbnz {w(T)}, #27, {slow}f", f"{join}:")
        v_output(g)
        again = [f"ldr q{VD}, [{g.env}, {g.word('d')}]"] if reads_d else []
        g.cold += [f"{slow}:", "msr fpsr, xzr", *again, *lines,
                   f"mrs {T}, fpsr", f"tbz {w(T)}, #27, {join}b",
                   f"str {w(T)}, [{g.env}, %[qc]]", f"b {join}b"]
    return body


class Fp:
    """ How a floating-point body makes sure that the host's result is the
    guest's, with what it does to the guest's FPSR.

    Host and guest compute the same, and raise the same flags, if they have
    the same FPCR. The host's is 0, and nearly always, the guest's is too, so
    the body first runs the instruction and checks that it is, that the guest
    has FPSR.IXC set already if the instruction can be inexact, and with
    check, from the operands or the result, that it raised no other flag.

    If one of these is not so, it runs the instruction again with the guest's
    FPCR, and adds the flags that the host's FPSR then has to the guest's.
    That is always right; it is slow only because the host waits for all that
    is in flight before it reads or writes these registers. FPCR.AH, NEP and
    FIZ are for the translator to refuse, as a host may not have them. """

    def __init__(self, lines, check=None, inexact=True, reads_d=False,
                 zero_ok=None, output=v_output, inputs=v_inputs):
        self.lines = lines
        self.check = check
        self.inexact = inexact
        self.reads_d = reads_d
        self.zero_ok = zero_ok
        self.output = output
        self.inputs = inputs

    def __call__(self, g):
        env = g.env
        slow, join = g._labels()
        failed, _ = g._labels()
        self.inputs(g, self.reads_d)
        g.emit(f"ldr {w(S1)}, [{env}, %[fpcr]]", f"cbnz {w(S1)}, {slow}f")
        if self.inexact:
            g.emit(f"ldr {w(S2)}, [{env}, %[fpsr]]",
                   f"tbz {w(S2)}, #4, {slow}f")
        g.emit(*self.lines)
        if self.check:
            self.check(g, failed if self.zero_ok else slow)
        g.emit(f"{join}:")
        self.output(g)
        if self.zero_ok:
            # A result that failed the check, but is an exact zero.
            g.cold += [f"{failed}:", *self.zero_ok(join, slow)]
        again = ([f"ldr q{VD}, [{env}, {g.word('d')}]"] if self.reads_d
                 else [])
        g.cold += [f"{slow}:", *again,
                   f"mrs {S3}, fpcr",
                   f"ldr {w(S1)}, [{env}, %[fpcr]]",
                   f"msr fpcr, {S1}",
                   "msr fpsr, xzr",
                   *self.lines,
                   f"mrs {S2}, fpsr",
                   f"msr fpcr, {S3}",
                   f"ldr {w(S1)}, [{env}, %[fpsr]]",
                   f"orr {w(S1)}, {w(S1)}, {w(S2)}",
                   f"str {w(S1)}, [{env}, %[fpsr]]",
                   f"b {join}b"]


# The exponent's lowest bit and its bias, by precision.
EXPONENT = {"s": (23, 127), "d": (52, 1023)}


def normal_result(v, fp):
    """ A check that the scalar result is normal, and not of the smallest
    exponent: it is then no NaN, infinity or tiny number, any of which may
    have raised a flag, and was not rounded up from a tiny one. """
    lsb, bias = EXPONENT[fp]
    r = w if fp == "s" else str

    def check(g, slow):
        g.emit(f"fmov {r(T)}, {fp}{v}",
               f"ubfx {r(T)}, {r(T)}, #{lsb}, #{63 - lsb if fp == 'd' else 8}",
               f"sub {w(T)}, {w(T)}, #2",
               f"cmp {w(T)}, #{2 * bias - 1}",
               f"b.hs {slow}f")
    return check


def lanes_max(g, v, t, dest):
    """ dest = the unsigned maximum of the 32-bit parts of v, which holds an
    arrangement t. """
    g.emit(f"umaxp v{v}.2s, v{v}.2s, v{v}.2s" if t == "2s" else
           f"umaxv s{v}, v{v}.4s",
           f"fmov {w(dest)}, s{v}")


def normal_lanes(v, t):
    """ normal_result() for every lane. """
    lsb, bias = EXPONENT[t[1]]

    def check(g, slow):
        g.emit(f"shl v4.{t}, v{v}.{t}, #1",
               f"ushr v4.{t}, v4.{t}, #{lsb + 1}",
               "movi v5.4s, #2",
               *(["ushr v5.2d, v5.2d, #32"] if t == "2d" else []),
               f"sub v4.{t}, v4.{t}, v5.{t}")
        lanes_max(g, 4, t, T)
        g.emit(f"cmp {w(T)}, #{2 * bias - 1}", f"b.hs {slow}f")
    return check


def normal_upper(g, slow):
    """ normal_lanes() for the upper two lanes of a result of 4S. """
    g.emit(f"ext v6.16b, v{VD}.16b, v{VD}.16b, #8")
    normal_lanes(6, "2s")(g, slow)


def no_nan(regs, fp):
    """ A check that no operand is a NaN, for what raises no other flag. """
    def check(g, slow):
        assert len(regs) <= 2, regs
        g.emit(f"fcmp {fp}{regs[0]}, {fp}{regs[-1]}", f"b.vs {slow}f")
    return check


def no_nan_lanes(regs, t):
    def check(g, slow):
        g.emit(*(f"fcmeq v{4 + i}.{t}, v{v}.{t}, v{v}.{t}"
                 for i, v in enumerate(regs)))
        if len(regs) == 2:
            g.emit("and v4.16b, v4.16b, v5.16b")
        # The complement has a lane of ones for each that had a NaN.
        g.emit("mvn v4.16b, v4.16b")
        lanes_max(g, 4, t, T)
        g.emit(f"cbnz {w(T)}, {slow}f")
    return check


def in_range(fp, bits, signed):
    """ A check that a scalar operand is well within the range of integers of
    bits bits. """
    lsb, bias = EXPONENT[fp]
    r = w if fp == "s" else str

    def check(g, slow):
        # The sign is above the exponent, so that for an unsigned result any
        # negative number is out of range.
        g.emit(f"fmov {r(T)}, {fp}{VN}",
               f"ubfx {r(T)}, {r(T)}, #{lsb}, "
               f"#{(63 if fp == 'd' else 31) - lsb + (not signed)}",
               f"cmp {w(T)}, #{bias + bits - 2}",
               f"b.hs {slow}f")
    return check


def in_range_lanes(t, signed):
    lsb, bias = EXPONENT[t[1]]
    bits = {"s": 32, "d": 64}[t[1]]

    def check(g, slow):
        g.emit(*([f"shl v4.{t}, v{VN}.{t}, #1",
                  f"ushr v4.{t}, v4.{t}, #{lsb + 1}"] if signed else
                 [f"ushr v4.{t}, v{VN}.{t}, #{lsb}"]))
        lanes_max(g, 4, t, T)
        g.emit(f"cmp {w(T)}, #{bias + bits - 2}", f"b.hs {slow}f")
    return check


def exact_zero_sum(fp):
    """ A sum or difference that is zero is exact. """
    return lambda join, slow: [f"fcmp {fp}{VD}, #0.0", f"b.eq {join}b",
                               f"b {slow}f"]


def exact_zero_product(fp):
    """ A product that is zero is exact if one of the factors is zero, as is
    its sum with an addend, whatever that is. """
    return lambda join, slow: [
        f"fcmp {fp}{VD}, #0.0", f"b.ne {slow}f",
        f"fcmp {fp}{VN}, #0.0", f"b.eq {join}b",
        f"fcmp {fp}{VM}, #0.0", f"b.eq {join}b", f"b {slow}f"]


def exact_zero_lanes(t, product):
    """ exact_zero_sum() or exact_zero_product() for every lane, with the
    check of the other lanes. """
    def cold(join, slow):
        # A lane that is an exact zero counts as 1.
        g = rcg.Body(rcg.Gadget("", []), rcg.CheckHarness(), ())
        g.emit(f"fcmeq v6.{t}, v{VD}.{t}, #0.0")
        if product:
            g.emit(f"fcmeq v7.{t}, v{VN}.{t}, #0.0",
                   f"fcmeq v5.{t}, v{VM}.{t}, #0.0",
                   "orr v7.16b, v7.16b, v5.16b", "and v6.16b, v6.16b, v7.16b")
        g.emit(f"fmov v7.{t}, #1.0", f"bsl v6.16b, v7.16b, v{VD}.16b")
        normal_lanes(6, t)(g, slow)
        return [*g.hot, f"b {join}b"]
    return cold


# Loads and stores of a V register, by width.
V_WIDTHS = (8, 16, 32, 64, 128)

# Three registers of the same type, by U and opcode: the name, the sizes (0 to
# 3 for B to D) and how it is special: "d" reads the destination, "q"
# saturates.
THREE_SAME = {
    (0, 0x00): ("shadd", "012"), (1, 0x00): ("uhadd", "012"),
    (0, 0x01): ("sqadd", "0123", "q"), (1, 0x01): ("uqadd", "0123", "q"),
    (0, 0x02): ("srhadd", "012"), (1, 0x02): ("urhadd", "012"),
    (0, 0x04): ("shsub", "012"), (1, 0x04): ("uhsub", "012"),
    (0, 0x05): ("sqsub", "0123", "q"), (1, 0x05): ("uqsub", "0123", "q"),
    (0, 0x06): ("cmgt", "0123"), (1, 0x06): ("cmhi", "0123"),
    (0, 0x07): ("cmge", "0123"), (1, 0x07): ("cmhs", "0123"),
    (0, 0x08): ("sshl", "0123"), (1, 0x08): ("ushl", "0123"),
    (0, 0x09): ("sqshl", "0123", "q"), (1, 0x09): ("uqshl", "0123", "q"),
    (0, 0x0a): ("srshl", "0123"), (1, 0x0a): ("urshl", "0123"),
    (0, 0x0b): ("sqrshl", "0123", "q"), (1, 0x0b): ("uqrshl", "0123", "q"),
    (0, 0x0c): ("smax", "012"), (1, 0x0c): ("umax", "012"),
    (0, 0x0d): ("smin", "012"), (1, 0x0d): ("umin", "012"),
    (0, 0x0e): ("sabd", "012"), (1, 0x0e): ("uabd", "012"),
    (0, 0x0f): ("saba", "012", "d"), (1, 0x0f): ("uaba", "012", "d"),
    (0, 0x10): ("add", "0123"), (1, 0x10): ("sub", "0123"),
    (0, 0x11): ("cmtst", "0123"), (1, 0x11): ("cmeq", "0123"),
    (0, 0x12): ("mla", "012", "d"), (1, 0x12): ("mls", "012", "d"),
    (0, 0x13): ("mul", "012"), (1, 0x13): ("pmul", "0"),
    (0, 0x14): ("smaxp", "012"), (1, 0x14): ("umaxp", "012"),
    (0, 0x15): ("sminp", "012"), (1, 0x15): ("uminp", "012"),
    (0, 0x16): ("sqdmulh", "12", "q"), (1, 0x16): ("sqrdmulh", "12", "q"),
    (0, 0x17): ("addp", "0123"),
}
# Those of them that have a scalar form: with D registers, or of any size if
# they saturate.
SCALAR_THREE_SAME = ("cmgt", "cmhi", "cmge", "cmhs", "sshl", "ushl", "srshl",
                     "urshl", "add", "sub", "cmtst", "cmeq")

# The logical operations, by U and size.
LOGIC = {(0, 0): "and", (0, 1): "bic", (0, 2): "orr", (0, 3): "orn",
         (1, 0): "eor", (1, 1): "bsl", (1, 2): "bit", (1, 3): "bif"}

# Three registers, floating point, by U, the upper bit of size and opcode: the
# name and what to check: the result ("r") or the operands for NaNs ("n");
# "d" reads the destination, and "s" has a scalar form too. A result of zero is
# exact for sums ("0"), and for products if a factor is zero ("x").
FP_THREE_SAME = {
    (0, 0, 0x18): ("fmaxnm", "n"), (1, 0, 0x18): ("fmaxnmp", "n"),
    (0, 1, 0x18): ("fminnm", "n"), (1, 1, 0x18): ("fminnmp", "n"),
    (0, 0, 0x19): ("fmla", "rdx"), (0, 1, 0x19): ("fmls", "rdx"),
    (0, 0, 0x1a): ("fadd", "r0"), (1, 0, 0x1a): ("faddp", "r0"),
    (0, 1, 0x1a): ("fsub", "r0"), (1, 1, 0x1a): ("fabd", "rs0"),
    (0, 0, 0x1b): ("fmulx", "rsx"), (1, 0, 0x1b): ("fmul", "rx"),
    (0, 0, 0x1c): ("fcmeq", "ns"), (1, 0, 0x1c): ("fcmge", "ns"),
    (1, 1, 0x1c): ("fcmgt", "ns"),
    (1, 0, 0x1d): ("facge", "ns"), (1, 1, 0x1d): ("facgt", "ns"),
    (0, 0, 0x1e): ("fmax", "n"), (1, 0, 0x1e): ("fmaxp", "n"),
    (0, 1, 0x1e): ("fmin", "n"), (1, 1, 0x1e): ("fminp", "n"),
    (0, 0, 0x1f): ("frecps", "rs"), (0, 1, 0x1f): ("frsqrts", "rs"),
    (1, 0, 0x1f): ("fdiv", "r"),
}

# Three registers of different types, by U and opcode, as THREE_SAME, with the
# size of the narrow one. Those that end in "hn" write the upper half with Q,
# and keep the lower.
THREE_DIFF = {
    (0, 0x0): ("saddl", "012"), (1, 0x0): ("uaddl", "012"),
    (0, 0x1): ("saddw", "012"), (1, 0x1): ("uaddw", "012"),
    (0, 0x2): ("ssubl", "012"), (1, 0x2): ("usubl", "012"),
    (0, 0x3): ("ssubw", "012"), (1, 0x3): ("usubw", "012"),
    (0, 0x4): ("addhn", "012"), (1, 0x4): ("raddhn", "012"),
    (0, 0x5): ("sabal", "012", "d"), (1, 0x5): ("uabal", "012", "d"),
    (0, 0x6): ("subhn", "012"), (1, 0x6): ("rsubhn", "012"),
    (0, 0x7): ("sabdl", "012"), (1, 0x7): ("uabdl", "012"),
    (0, 0x8): ("smlal", "012", "d"), (1, 0x8): ("umlal", "012", "d"),
    (0, 0x9): ("sqdmlal", "12", "dq"),
    (0, 0xa): ("smlsl", "012", "d"), (1, 0xa): ("umlsl", "012", "d"),
    (0, 0xb): ("sqdmlsl", "12", "dq"),
    (0, 0xc): ("smull", "012"), (1, 0xc): ("umull", "012"),
    (0, 0xd): ("sqdmull", "12", "q"),
    (0, 0xe): ("pmull", "0"),
}

# One register, by U and opcode, as THREE_SAME. "n" is for those that narrow:
# they write the upper half with Q, and keep the lower; "s" for a scalar form
# with D registers.
TWO_MISC = {
    (0, 0x00): ("rev64", "012"), (1, 0x00): ("rev32", "01"),
    (0, 0x01): ("rev16", "0"),
    (0, 0x02): ("saddlp", "012"), (1, 0x02): ("uaddlp", "012"),
    (0, 0x03): ("suqadd", "0123", "dq"), (1, 0x03): ("usqadd", "0123", "dq"),
    (0, 0x04): ("cls", "012"), (1, 0x04): ("clz", "012"),
    (0, 0x05): ("cnt", "0"), (1, 0x05): ("not_rbit", "01"),
    (0, 0x06): ("sadalp", "012", "d"), (1, 0x06): ("uadalp", "012", "d"),
    (0, 0x07): ("sqabs", "0123", "q"), (1, 0x07): ("sqneg", "0123", "q"),
    (0, 0x08): ("cmgt0", "0123", "s"), (1, 0x08): ("cmge0", "0123", "s"),
    (0, 0x09): ("cmeq0", "0123", "s"), (1, 0x09): ("cmle0", "0123", "s"),
    (0, 0x0a): ("cmlt0", "0123", "s"),
    (0, 0x0b): ("abs", "0123", "s"), (1, 0x0b): ("neg", "0123", "s"),
    (0, 0x12): ("xtn", "012", "n"), (1, 0x12): ("sqxtun", "012", "nq"),
    (1, 0x13): ("shll", "012"),
    (0, 0x14): ("sqxtn", "012", "nq"), (1, 0x14): ("uqxtn", "012", "nq"),
}

# The same for floating point, by U, the upper bit of size and opcode: what to
# check is as for FP_THREE_SAME, or that the operands are in the range of a
# signed ("i") or unsigned ("u") integer, or nothing ("-"). "x" may be
# inexact. All have a scalar form but those with "v".
FP_TWO_MISC = {
    (0, 0, 0x18): ("frintn", "nv"), (1, 0, 0x18): ("frinta", "nv"),
    (0, 0, 0x19): ("frintm", "nv"), (1, 0, 0x19): ("frintx", "nxv"),
    (0, 1, 0x18): ("frintp", "nv"),
    (0, 1, 0x19): ("frintz", "nv"), (1, 1, 0x19): ("frinti", "nv"),
    (0, 0, 0x1a): ("fcvtns", "ix"), (1, 0, 0x1a): ("fcvtnu", "ux"),
    (0, 0, 0x1b): ("fcvtms", "ix"), (1, 0, 0x1b): ("fcvtmu", "ux"),
    (0, 0, 0x1c): ("fcvtas", "ix"), (1, 0, 0x1c): ("fcvtau", "ux"),
    (0, 1, 0x1a): ("fcvtps", "ix"), (1, 1, 0x1a): ("fcvtpu", "ux"),
    (0, 1, 0x1b): ("fcvtzs", "ix"), (1, 1, 0x1b): ("fcvtzu", "ux"),
    (0, 0, 0x1d): ("scvtf", "-x"), (1, 0, 0x1d): ("ucvtf", "-x"),
    (0, 1, 0x0c): ("fcmgt0", "n"), (1, 1, 0x0c): ("fcmge0", "n"),
    (0, 1, 0x0d): ("fcmeq0", "n"), (1, 1, 0x0d): ("fcmle0", "n"),
    (0, 1, 0x0e): ("fcmlt0", "n"),
    (0, 1, 0x1d): ("frecpe", "r"), (1, 1, 0x1d): ("frsqrte", "r"),
    (1, 1, 0x1f): ("fsqrt", "rxv"),
}

# Across the lanes, by U and opcode.
ACROSS = {
    (0, 0x03): "saddlv", (1, 0x03): "uaddlv", (0, 0x0a): "smaxv",
    (1, 0x0a): "umaxv", (0, 0x1a): "sminv", (1, 0x1a): "uminv",
    (0, 0x1b): "addv",
}
# The same for floating point, by the upper bit of size and opcode.
FP_ACROSS = {(0, 0x0c): "fmaxnmv", (1, 0x0c): "fminnmv", (0, 0x0f): "fmaxv",
             (1, 0x0f): "fminv"}

PERMUTE = {1: "uzp1", 2: "trn1", 3: "zip1", 5: "uzp2", 6: "trn2", 7: "zip2"}

# Shifts by an immediate, by U and opcode: the name, the direction, what
# shifts by a register instead, as in THREE_SAME, and then what is done with
# that: it is added to the destination ("add"), or inserted ("ins").
SHIFT_IMM = {
    (0, 0x00): ("sshr", "r", (0, 0x08), None),
    (1, 0x00): ("ushr", "r", (1, 0x08), None),
    (0, 0x02): ("ssra", "r", (0, 0x08), "add"),
    (1, 0x02): ("usra", "r", (1, 0x08), "add"),
    (0, 0x04): ("srshr", "r", (0, 0x0a), None),
    (1, 0x04): ("urshr", "r", (1, 0x0a), None),
    (0, 0x06): ("srsra", "r", (0, 0x0a), "add"),
    (1, 0x06): ("ursra", "r", (1, 0x0a), "add"),
    (1, 0x08): ("sri", "r", (1, 0x08), "ins"),
    (0, 0x0a): ("shl", "l", (1, 0x08), None),
    (1, 0x0a): ("sli", "l", (1, 0x08), "ins"),
    (0, 0x0e): ("sqshl_i", "l", (0, 0x09), "sat"),
    (1, 0x0e): ("uqshl_i", "l", (1, 0x09), "sat"),
}
# Those that narrow: how to shift by a register, and how to narrow then.
SHIFT_NARROW = {
    (0, 0x10): ("shrn", "ushl", "xtn"), (0, 0x11): ("rshrn", "urshl", "xtn"),
    (1, 0x10): ("sqshrun", "sshl", "sqxtun"),
    (1, 0x11): ("sqrshrun", "srshl", "sqxtun"),
    (0, 0x12): ("sqshrn", "sshl", "sqxtn"),
    (0, 0x13): ("sqrshrn", "srshl", "sqxtn"),
    (1, 0x12): ("uqshrn", "ushl", "uqxtn"),
    (1, 0x13): ("uqrshrn", "urshl", "uqxtn"),
}

# By an element, by U and opcode: the vector instruction that does it with
# every lane of the second operand that element, of THREE_SAME, THREE_DIFF or
# FP_THREE_SAME.
BY_ELEMENT = {
    (1, 0x0): "mla", (1, 0x4): "mls", (0, 0x8): "mul",
    (0, 0xc): "sqdmulh", (0, 0xd): "sqrdmulh",
    (0, 0x2): "smlal", (0, 0x6): "smlsl", (0, 0xa): "smull",
    (1, 0x2): "umlal", (1, 0x6): "umlsl", (1, 0xa): "umull",
    (0, 0x3): "sqdmlal", (0, 0x7): "sqdmlsl", (0, 0xb): "sqdmull",
}
FP_BY_ELEMENT = {(0, 0x1): "fmla", (0, 0x5): "fmls", (0, 0x9): "fmul",
                 (1, 0x9): "fmulx"}

# The crypto instructions, whole: whether they have a second operand, and
# read the destination.
CRYPTO = {
    "aese": (0x4e284800, "d"), "aesd": (0x4e285800, "d"),
    "aesmc": (0x4e286800, ""), "aesimc": (0x4e287800, ""),
    "sha1h": (0x5e280800, ""), "sha1su1": (0x5e281800, "d"),
    "sha256su0": (0x5e282800, "d"),
    "sha1c": (0x5e000000, "md"), "sha1p": (0x5e001000, "md"),
    "sha1m": (0x5e002000, "md"), "sha1su0": (0x5e003000, "md"),
    "sha256h": (0x5e004000, "md"), "sha256h2": (0x5e005000, "md"),
    "sha256su1": (0x5e006000, "md"),
    "pmull_1q": (0x0ee0e000, "m"), "pmull2_1q": (0x4ee0e000, "m"),
}


def three_same_key(name, size, q):
    u, opcode = next(k for k, v in THREE_SAME.items() if v[0] == name)
    return q << 30 | u << 29 | 0x0e200400 | size << 22 | opcode << 11


def three_diff_key(name, size, q):
    u, opcode = next(k for k, v in THREE_DIFF.items() if v[0] == name)
    return q << 30 | u << 29 | 0x0e200000 | size << 22 | opcode << 12


def fp_three_same_key(name, sz, q):
    u, a, opcode = next(k for k, v in FP_THREE_SAME.items() if v[0] == name)
    return (q << 30 | u << 29 | 0x0e200400 | a << 23 | sz << 22 | opcode << 11)


def two_misc_key(name, size, q):
    u, opcode = next(k for k, v in TWO_MISC.items() if v[0] == name)
    return q << 30 | u << 29 | 0x0e200800 | size << 22 | opcode << 12


def three(name, key, how="", **kw):
    """ A gadget with two operands that are V registers. """
    body = qc_body if "q" in how else v_body
    return Simd(name, key, RM | RN | RD, ["d", "n", "m"],
                body([inst(key, m=VM)], "d" in how), **kw)


def two(name, key, how="", **kw):
    """ The same with one. """
    body = qc_body if "q" in how else v_body
    return Simd(name, key, RN | RD, ["d", "n"], body([inst(key)], "d" in how),
                **kw)


def vector_gadgets():
    for (u, opcode), (name, sizes, *how) in THREE_SAME.items():
        for size in map(int, sizes):
            for q in (0, 1):
                if q or size < 3:
                    yield three(f"{name}_{arrangement(size, q)}",
                                three_same_key(name, size, q), *how)
            if (name in SCALAR_THREE_SAME and size == 3) or how == ["q"]:
                yield three(f"{name}_{'bhsd'[size]}",
                            three_same_key(name, size, 0) | 0x50000000, *how)
    for (u, size), name in LOGIC.items():
        for q in (0, 1):
            yield three(f"v{name}_{arrangement(0, q)}",
                        q << 30 | u << 29 | 0x0e201c00 | size << 22,
                        "d" if name in ("bsl", "bit", "bif") else "")
    for (u, opcode), (name, sizes, *how) in THREE_DIFF.items():
        for size in map(int, sizes):
            for q in (0, 1):
                how_q = "".join(how) + ("d" if q and name.endswith("hn")
                                        else "")
                yield three(f"{name}{'2' * q}_{arrangement(size, q)}",
                            three_diff_key(name, size, q), how_q)
    for (u, opcode), (name, sizes, *how) in TWO_MISC.items():
        how = "".join(how)
        for size in map(int, sizes):
            for q in (0, 1):
                if q or size < 3:
                    # NOT is of size 0, and RBIT of size 1, but both have
                    # bytes.
                    op = ("not", "rbit")[size] if name == "not_rbit" else name
                    yield two(f"{op}_{arrangement(size, q)}",
                              two_misc_key(name, size, q),
                              how + ("d" if q and "n" in how else ""))
            if ("s" in how and size == 3) or "q" in how:
                yield two(f"{name}_{'bhsd'[size]}",
                          two_misc_key(name, size, 0) | 0x50000000, how)
    for (u, opcode), name in ACROSS.items():
        for size in range(3):
            for q in (0, 1):
                if q or size < 2:
                    yield two(f"{name}_{arrangement(size, q)}",
                              q << 30 | u << 29 | 0x0e300800 | size << 22 |
                              opcode << 12)
    # ADDP of the two lanes of a register.
    yield two("addp_d", 0x5ef1b800)
    for opcode, name in PERMUTE.items():
        for size in range(4):
            for q in (0, 1):
                if q or size < 3:
                    yield three(f"{name}_{arrangement(size, q)}",
                                q << 30 | 0x0e000800 | size << 22 |
                                opcode << 12)
    for q in (0, 1):
        for index in range(16 if q else 8):
            yield three(f"ext_{arrangement(0, q)}_{index}",
                        q << 30 | 0x2e000000 | index << 11)
        # TBL and TBX of one register, and TBL of two.
        for op, name in enumerate(("tbl", "tbx")):
            yield three(f"{name}_{arrangement(0, q)}",
                        q << 30 | 0x0e000000 | op << 12, "d" * op)
        yield Simd(f"tbl2_{arrangement(0, q)}", q << 30 | 0x0e002000,
                   RM | RN | RD, ["d", "n", "n2", "m"], tbl2_body(q))
    for name, (key, how) in CRYPTO.items():
        yield (three if "m" in how else two)(name, key, how,
                                             flags=(SIMD_CRYPTO,))
    yield from shift_gadgets()
    yield from element_gadgets()


def tbl2_body(q):
    def body(g):
        for word, n in (("n", 16), ("n2", 17), ("m", VM)):
            g.emit(f"ldr q{n}, [{g.env}, {g.word(word)}]")
        t = arrangement(0, q)
        g.emit(f"tbl v{VD}.{t}, {{v16.16b, v17.16b}}, v{VM}.{t}")
        v_output(g)
    return body


def shift_gadgets():
    def dup(size, word):
        return lambda g: (f"dup v{VM}.{arrangement(size, 1)}, "
                          f"{view(g.word(word), 64 if size == 3 else 32)}")

    def shift(size, lines, then, amount):
        """ A body of lines with the amount in every lane of V1. """
        def body(g):
            g.emit(amount(g))
            reads_d = then in ("add", "ins", "d")
            if then == "sat":
                qc_body(lines, False)(g)
                return
            v_inputs(g, reads_d)
            if then == "ins":
                g.emit(lines[0], dup(size, "mask")(g), *lines[1:])
            else:
                g.emit(*lines)
            v_output(g)
        return body

    def spec(name, key, size, words, body, right):
        # The amount is in the bits of immh:immb below its highest that is
        # set, which says the size.
        return Simd(name, key | 1 << (19 + size),
                    ((1 << (3 + size)) - 1) << 16 | RN | RD, words, body,
                    (SIMD_RIGHT,) if right else (), "shift")

    for (u, opcode), (name, way, by_reg, then) in SHIFT_IMM.items():
        by_reg = THREE_SAME[by_reg][0]
        words = ["d", "n", "sh", *(["mask"] if then == "ins" else [])]
        for size in range(4):
            for q in (0, 1, 2):
                if q == 0 and size == 3:
                    continue
                # Scalar.
                if q == 2 and size < 3 and then != "sat":
                    continue
                scalar = 0x50000000 if q == 2 else 0
                q_ = q & 1
                key = q_ << 30 | u << 29 | 0x0f000400 | opcode << 11 | scalar
                d = VN if then in ("add", "ins") else VD
                lines = [inst(three_same_key(by_reg, size, q_) | scalar, d=d,
                              m=VM)]
                if then == "add":
                    lines.append(inst(three_same_key("add", size, q_) | scalar,
                                      n=VD, m=VN))
                elif then == "ins":
                    # BIT: the bits of V0 where the mask, in V1, is set.
                    lines.append(inst(q_ << 30 | 0x2ea01c00, m=VM))
                    if scalar:
                        lines = [inst(three_same_key(by_reg, size, 0) | scalar,
                                      d=d, m=VM), inst(0x2ea01c00, m=VM)]
                t = "bhsd"[size] if scalar else arrangement(size, q_)
                yield spec(f"{name}_{t}", key, size, words,
                           shift(size, lines, then, dup(size, "sh")),
                           way == "r")
    for (u, opcode), (name, by_reg, narrow) in SHIFT_NARROW.items():
        for size in range(3):
            for q in (0, 1):
                key = q << 30 | u << 29 | 0x0f000400 | opcode << 11
                lines = [inst(three_same_key(by_reg, size + 1, 1), d=VN, m=VM),
                         inst(two_misc_key(narrow, size, q))]
                sat = narrow != "xtn"

                def body(g, lines=lines, q=q, sat=sat, size=size):
                    g.emit(dup(size + 1, "sh")(g))
                    if sat:
                        qc_body(lines[1:], q, before=lines[:1])(g)
                    else:
                        v_body(lines, q)(g)

                yield spec(f"{name}{'2' * q}_{arrangement(size, q)}", key,
                           size, ["d", "n", "sh"], body, True)
    # SSHLL and USHLL: extend, then shift.
    for u, name in enumerate(("sshll", "ushll")):
        for size in range(3):
            for q in (0, 1):
                key = q << 30 | u << 29 | 0x0f00a400
                lines = [inst(key | 1 << (19 + size), d=VN),
                         inst(three_same_key("ushl", size + 1, 1), m=VM)]
                yield spec(f"{name}{'2' * q}_{arrangement(size, q)}", key,
                           size, ["d", "n", "sh"],
                           shift(size + 1, lines, None, dup(size + 1, "sh")),
                           False)


# L, M and H, which are part of the index of an element, or of the register.
ELEMENT_FREE = 1 << 21 | RM | 1 << 11 | RN | RD


def element_input(size):
    """ Every lane of V1 = the element at the env offset in elt. """
    def inputs(g, reads_d=False):
        g.emit(f"add {T}, {g.env}, {g.word('elt')}",
               f"ld1r {{v{VM}.{arrangement(size, 1)}}}, [{T}]")
        v_inputs(g, reads_d)
    return inputs


def element_gadgets():
    words = ["d", "n", "elt"]
    for (u, opcode), name in BY_ELEMENT.items():
        long = name.endswith("l") and name != "mul"
        table = THREE_DIFF if long else THREE_SAME
        how = "".join(next(v[2:] for v in table.values() if v[0] == name) or ())
        for size in (1, 2):
            for q in (0, 1):
                key = q << 30 | u << 29 | 0x0f000000 | size << 22 | opcode << 12
                lines = [inst((three_diff_key if long else three_same_key)(
                    name, size, q), m=VM)]

                body = (qc_body if "q" in how else v_body)(
                    lines, "d" in how, element_input(size))
                yield Simd(f"{name}{'2' * (q and long)}_"
                           f"{arrangement(size, q)}_elt", key, ELEMENT_FREE,
                           words, body, file="shift")
    for (u, opcode), name in FP_BY_ELEMENT.items():
        reads_d = name in ("fmla", "fmls")
        for sz in (0, 1):
            fp = "sd"[sz]
            for q in (0, 1):
                if sz and not q:
                    continue
                t = arrangement(2 + sz, q)
                key = (q << 30 | u << 29 | 0x0f800000 | sz << 22 |
                       opcode << 12)
                yield Simd(f"{name}_{t}_elt", key, ELEMENT_FREE, words,
                           Fp([inst(fp_three_same_key(name, sz, q), m=VM)],
                              normal_lanes(VD, t), reads_d=reads_d,
                              zero_ok=exact_zero_lanes(t, True),
                              inputs=element_input(2 + sz)),
                           (SIMD_FP,), "fp")
            scalar = {"fmul": 0x1e200800, "fmulx": 0x5e20dc00,
                      "fmla": 0x1f000000 | VD << 10,
                      "fmls": 0x1f008000 | VD << 10}[name] | sz << 22
            yield Simd(f"{name}_{fp}_elt",
                       u << 29 | 0x5f800000 | sz << 22 | opcode << 12,
                       ELEMENT_FREE, words,
                       Fp([inst(scalar, m=VM)], normal_result(VD, fp),
                          reads_d=reads_d, zero_ok=exact_zero_product(fp),
                          inputs=element_input(2 + sz)),
                       (SIMD_FP,), "fp")


def fp_vector_gadgets():
    def gadget(name, key, words, *args, **kw):
        free = RN | RD | (RM if "m" in words else 0)
        return Simd(name, key, free, words, Fp(*args, **kw), (SIMD_FP,), "fp")

    for (u, a, opcode), (name, how) in FP_THREE_SAME.items():
        for sz in (0, 1):
            fp = "sd"[sz]
            for q in (0, 1):
                if sz and not q:
                    continue
                t = arrangement(2 + sz, q)
                key = fp_three_same_key(name, sz, q)
                yield gadget(f"{name}_{t}", key, ["d", "n", "m"],
                             [inst(key, m=VM)],
                             normal_lanes(VD, t) if "r" in how
                             else no_nan_lanes((VN, VM), t),
                             inexact="r" in how, reads_d="d" in how,
                             zero_ok=exact_zero_lanes(t, "x" in how)
                             if "x" in how or "0" in how else None)
            if "s" in how:
                key = fp_three_same_key(name, sz, 0) | 0x50000000
                yield gadget(f"{name}_{fp}", key, ["d", "n", "m"],
                             [inst(key, m=VM)],
                             normal_result(VD, fp) if "r" in how
                             else no_nan((VN, VM), fp), inexact="r" in how)
    for (u, a, opcode), (name, how) in FP_TWO_MISC.items():
        for sz in (0, 1):
            fp, bits = "sd"[sz], (32, 64)[sz]
            base = u << 29 | 0x0e200800 | a << 23 | sz << 22 | opcode << 12
            for q in (0, 1, 2):
                if q == 0 and sz or q == 2 and "v" in how:
                    continue
                if q == 2:
                    key = base | 0x50000000
                    check = {"n": no_nan((VN,), fp),
                             "r": normal_result(VD, fp),
                             "i": in_range(fp, bits, True),
                             "u": in_range(fp, bits, False),
                             "-": None}[how[0]]
                    t = fp
                else:
                    key = base | q << 30
                    t = arrangement(2 + sz, q)
                    check = {"n": no_nan_lanes((VN,), t),
                             "r": normal_lanes(VD, t),
                             "i": in_range_lanes(t, True),
                             "u": in_range_lanes(t, False),
                             "-": None}[how[0]]
                yield gadget(f"{name}_{t}", key, ["d", "n"], [inst(key)],
                             check, inexact="x" in how)
    for q in (0, 1):
        key = q << 30 | 0x0e617800
        yield gadget(f"fcvtl{'2' * q}_2d", key, ["d", "n"], [inst(key)],
                     no_nan_lanes((VD,), "2d"), inexact=False)
        key = q << 30 | 0x0e616800
        yield gadget(f"fcvtn{'2' * q}", key, ["d", "n"], [inst(key)],
                     normal_upper if q else normal_lanes(VD, "2s"),
                     reads_d=bool(q))
    for (a, opcode), name in FP_ACROSS.items():
        key = 0x6e300800 | a << 23 | opcode << 12
        yield gadget(f"{name}_4s", key, ["d", "n"], [inst(key)],
                     no_nan_lanes((VN,), "4s"), inexact=False)
    # Of the two lanes of a register.
    for sz in (0, 1):
        fp, t = "sd"[sz], ("2s", "2d")[sz]
        yield gadget(f"faddp_{fp}", 0x7e30d800 | sz << 22, ["d", "n"],
                     [inst(0x7e30d800 | sz << 22)], normal_result(VD, fp),
                     zero_ok=exact_zero_sum(fp))
        for name, key in (("fmaxnmp", 0x7e30c800), ("fmaxp", 0x7e30f800),
                          ("fminnmp", 0x7eb0c800), ("fminp", 0x7eb0f800)):
            yield gadget(f"{name}_{fp}", key | sz << 22, ["d", "n"],
                         [inst(key | sz << 22)], no_nan_lanes((VN,), t),
                         inexact=False)


def fp_flags(g):
    """ The guest's flags from the host's, after FCMP. """
    cf, vf, nf, zf = map(w, (S3, S1, S2, T))
    g.emit(f"cset {cf}, cs", f"csetm {vf}, vs", f"csetm {nf}, mi",
           f"cset {zf}, ne", *g.store_flags(cf, vf, nf, zf))


def fp_scalar_gadgets():
    def gadget(name, key, words, *args, free=0, flags=(), **kw):
        free |= sum({"d": RD, "n": RN, "m": RM, "a": RA, "xd": RD,
                     "xn": RN}[word] for word in words)
        return Simd(name, key, free, words, Fp(*args, **kw),
                    (SIMD_FP, *flags), "fp")

    for ftype, fp in enumerate("sd"):
        base = 0x1e200000 | ftype << 22
        for opcode, name in enumerate(("fmul", "fdiv", "fadd", "fsub", "fmax",
                                       "fmin", "fmaxnm", "fminnm", "fnmul")):
            key = base | 0x800 | opcode << 12
            nan = name.startswith(("fmax", "fmin"))
            zero = (exact_zero_sum if name in ("fadd", "fsub") else
                    exact_zero_product if name in ("fmul", "fnmul") else None)
            yield gadget(f"{name}_{fp}", key, ["d", "n", "m"],
                         [inst(key, m=VM)],
                         no_nan((VN, VM), fp) if nan
                         else normal_result(VD, fp),
                         inexact=not nan, zero_ok=zero and zero(fp))
        for opcode, name in ((1, "fabs"), (2, "fneg")):
            key = base | 0x4000 | opcode << 15
            yield Simd(f"{name}_{fp}", key, RN | RD, ["d", "n"],
                       v_body([inst(key)]), (SIMD_FP,), "fp")
        key = base | 0x4000 | 3 << 15
        yield gadget(f"fsqrt_{fp}", key, ["d", "n"], [inst(key)],
                     normal_result(VD, fp))
        for opcode, name in enumerate(("frintn", "frintp", "frintm", "frintz",
                                       "frinta", None, "frintx", "frinti")):
            if name:
                key = base | 0x4000 | (8 + opcode) << 15
                yield gadget(f"{name}_{fp}", key, ["d", "n"], [inst(key)],
                             no_nan((VN,), fp), inexact=name == "frintx")
        for opcode, name in enumerate(("fmadd", "fmsub", "fnmadd", "fnmsub")):
            key = (0x1f000000 | ftype << 22 | (opcode >> 1) << 21 |
                   (opcode & 1) << 15)
            yield gadget(f"{name}_{fp}", key, ["d", "n", "m", "a"],
                         [inst(key, m=VM, a=VA)], normal_result(VD, fp),
                         zero_ok=exact_zero_product(fp))
        # Comparisons. The checks' own would raise the flags too early, but
        # these are what they would do.
        for opc, name in enumerate(("fcmp", "fcmp0", "fcmpe", "fcmpe0")):
            key = base | 0x2000 | opc << 3
            zero = opc & 1
            words = ["n"] if zero else ["n", "m"]
            yield gadget(f"{name}_{fp}", key, words,
                         [inst(key, d=None, m=None if zero else VM)],
                         lambda g, slow: g.emit(f"b.vs {slow}f"),
                         inexact=False, output=fp_flags,
                         flags=(SIMD_FLAGS_OUT,),
                         free=0)
        for c, cond in enumerate(CONDS):
            key = base | 0xc00 | c << 12
            yield Simd(f"fcsel_{fp}_{cond}", key, RM | RN | RD, ["d", "n", "m"],
                       fcsel_body(fp, cond), (SIMD_FLAGS_IN,), "fp")
            for e in (0, 1):
                key = base | 0x400 | c << 12 | e << 4
                yield Simd(f"fccmp{'e' * e}_{fp}_{cond}", key, RM | RN | 0xf,
                           ["n", "m", "nzcv"], fccmp_body(key, cond),
                           (SIMD_FP, SIMD_FLAGS_IN, SIMD_FLAGS_OUT), "fp")
        # Conversions to and from general registers.
        for sf, bits in enumerate(WIDTHS):
            for rmode, r in enumerate("npmz"):
                for u, s in enumerate("su"):
                    key = base | sf << 31 | rmode << 19 | u << 16
                    yield fcvt_gadget(f"fcvt{r}{s}{bits}_{fp}", key, fp, bits,
                                      not u, gadget)
            for u, s in enumerate("su"):
                key = base | sf << 31 | (4 + u) << 16
                yield fcvt_gadget(f"fcvta{s}{bits}_{fp}", key, fp, bits, not u,
                                  gadget)
                key = base | sf << 31 | (2 + u) << 16
                lines = [inst(key, xn=1)]

                def inputs(g, reads_d, bits=bits):
                    g.read_env(A, "xn", bits)
                name = f"{s}cvtf{bits}_{fp}"
                if fp == "d" and bits == 32:
                    # Exact, whatever FPCR says.
                    def body(g, lines=lines, inputs=inputs):
                        inputs(g, False)
                        g.emit(*lines)
                        v_output(g)
                    yield Simd(name, key, RN | RD, ["d", "xn"], body,
                               (SIMD_FP,), "fp")
                else:
                    yield gadget(name, key, ["d", "xn"], lines, inputs=inputs)
    # Between the precisions.
    yield gadget("fcvt_ds", 0x1e22c000, ["d", "n"], [inst(0x1e22c000)],
                 no_nan((VN,), "s"), inexact=False)
    yield gadget("fcvt_sd", 0x1e624000, ["d", "n"], [inst(0x1e624000)],
                 normal_result(VD, "s"))


def fcvt_gadget(name, key, fp, bits, signed, gadget):
    # The result is in X3, whose upper half a W register clears.
    def output(g):
        g.write_env(R, "xd")
    return gadget(name, key, ["xd", "n"], [inst(key, xd=3)],
                  in_range(fp, bits, signed), output=output)


def fcsel_body(fp, cond):
    def body(g):
        v_inputs(g)
        holds = g.cond(cond)
        g.emit(f"fcsel {fp}{VD}, {fp}{VN}, {fp}{VM}, {holds}")
        v_output(g)
    return body


def fccmp_body(key, cond):
    # FCMP or FCMPE, if cond holds; else no flag of FPSR may be raised.
    fcmp = inst(key & 0xffe00010 | 0x2000, d=None, m=VM)

    def body(g):
        fails, done = g._labels()
        holds = g.cond(cond)
        g.emit(f"b.{ARM_INVERT[holds]} {fails}f")
        Fp([fcmp], lambda g, slow: g.emit(f"b.vs {slow}f"), inexact=False,
           output=fp_flags)(g)
        g.emit(f"{done}:")
        g.cold += [f"{fails}:", *nzcv_flags(g, g.word("nzcv")), f"b {done}b"]
    return body


def copy_gadgets():
    """ What moves between general and V registers, and their elements, whose
    encodings the translator takes apart: the input is at any offset of env.
    """
    for size, r in enumerate("bhsd"):
        def dup(g, size=size):
            g.emit(f"add {T}, {g.env}, {g.word('n')}")
            q = g.spec.index[1]
            g.emit(f"ld1r {{v{VD}.{arrangement(size, q)}}}, [{T}]")
            v_output(g)

        for q in (0, 1):
            if q or size < 3:
                yield Insn(f"dup_{arrangement(size, q)}", ["d", "n"], dup,
                           "dup", (size, q), "simd")

        def low(g, r=r):
            g.emit(f"ldr {r}{VD}, [{g.env}, {g.word('n')}]")
            v_output(g)
        yield Insn(f"dup_{r}", ["d", "n"], low, "dup_s", size, "simd")
        for index in range(16 >> size):
            def ins(g, r=r, size=size, index=index):
                op = ("ldrb", "ldrh", "ldr", "ldr")[size]
                g.emit(f"ldr q{VD}, [{g.env}, {g.word('d')}]",
                       f"{op} {view(A, 64 if size == 3 else 32)}, "
                       f"[{g.env}, {g.word('n')}]",
                       f"mov v{VD}.{r}[{index}], "
                       f"{view(A, 64 if size == 3 else 32)}")
                v_output(g)
            yield Insn(f"ins_{r}{index}", ["d", "n"], ins, "ins",
                       (size, index), "simd")

        def umov(g, size=size):
            op = ("ldrb", "ldrh", "ldr", "ldr")[size]
            g.emit(f"{op} {view(A, 64 if size == 3 else 32)}, "
                   f"[{g.env}, {g.word('n')}]")
            g.write_env(A, "xd")
        yield Insn(f"umov_{r}", ["xd", "n"], umov, "umov", size, "simd")
        for sf, bits in enumerate(WIDTHS):
            if size < 2 + sf:
                def smov(g, size=size, bits=bits):
                    op = ("ldrsb", "ldrsh", "ldrsw")[size]
                    g.emit(f"{op} {view(A, bits)}, [{g.env}, {g.word('n')}]")
                    g.write_env(A, "xd")
                yield Insn(f"smov{bits}_{r}", ["xd", "n"], smov, "smov",
                           (size, sf), "simd")
    # MOVI and its like, by the operation and Q: BIC is AND of the inverse.
    for i, name in enumerate(("movi", "orr", "and")):
        for q in (0, 1):
            def modified(g, i=i, q=q, name=name):
                imm = g.word("imm64")
                if i == 0:
                    g.emit(f"dup v{VD}.2d, {imm}" if q else
                           f"fmov d{VD}, {imm}")
                else:
                    t = arrangement(0, q)
                    g.emit(f"ldr q{VD}, [{g.env}, {g.word('d')}]",
                           f"dup v{VM}.2d, {imm}",
                           f"{name} v{VD}.{t}, v{VD}.{t}, v{VM}.{t}")
                v_output(g)
            yield Insn(f"v{name}_imm_{arrangement(0, q)}", ["d", "imm64"],
                       modified, "modified", (i, q), "simd")


def ldst_v_body(width, nb, store, mode):
    """ A load or store of nb V registers of width bits. """
    def body(g):
        address(g, mode, width)
        words = ("d", "d2")[:nb]
        if store:
            for i, word in enumerate(words):
                g.emit(f"ldr q{i}, [{g.env}, {g.word(word)}]")
            g.store_v(range(nb), ADDR, width)
        else:
            g.load_v(range(nb), ADDR, width)
            for i, word in enumerate(words):
                g.emit(f"str q{i}, [{g.env}, {g.word(word)}]")
        write_back(g, mode)
    return body


def v_memory_gadgets():
    for m, mode in enumerate(MODES):
        for i, width in enumerate(V_WIDTHS):
            if not has_mode(width, mode):
                continue
            yield Insn(f"ldr_v{width}_{mode}", mem_words(mode, "d"),
                       ldst_v_body(width, 1, False, mode), "load_v", (i, m),
                       "vmem", loads=True)
            yield Insn(f"str_v{width}_{mode}", mem_words(mode, "d"),
                       ldst_v_body(width, 1, True, mode), "store_v", (i, m),
                       "vmem", stores=True)
    for m, mode in enumerate(MODES_IMM):
        words = mem_words(mode, "d", "d2")
        for i, width in enumerate(V_WIDTHS[2:]):
            yield Insn(f"ldp_v{width}_{mode}", words,
                       ldst_v_body(width, 2, False, mode), "ldp_v", (i, m),
                       "vmem", loads=True)
            yield Insn(f"stp_v{width}_{mode}", words,
                       ldst_v_body(width, 2, True, mode), "stp_v", (i, m),
                       "vmem", stores=True)
    # LD1R: one element to all.
    for size, width in enumerate((8, 16, 32, 64)):
        for q in (0, 1):
            t = arrangement(size, q)

            def ld1r(g, width=width, t=t):
                address(g, "i", width)
                g.load(A, ADDR, width)
                g.emit(f"dup v{VD}.{t}, {view(A, 64 if width == 64 else 32)}"
                       if t != "1d" else f"fmov d{VD}, {A}")
                v_output(g)
            yield Insn(f"ld1r_{t}", mem_words("i", "d"), ld1r, "ld1r",
                       (size, q), "vmem", loads=True)


def simd_gadgets():
    yield from v_memory_gadgets()
    yield from copy_gadgets()
    yield from vector_gadgets()
    yield from fp_vector_gadgets()
    yield from fp_scalar_gadgets()


def simd_hash(key, which, bits):
    """ Where the search for an encoding starts: rcg_simd_hash() in
    rcg.c.inc. """
    return (((key ^ which) * 0x9e3779b1) & 0xffffffff) >> (32 - bits)


def write_simd_table(specs, out):
    """ The table of the encodings that have a gadget, as a hash table for each
    of the masks that say which bits count. """
    p = lambda *a: print(*a, file=out)
    masks = sorted({spec.mask for spec in specs})
    for i, a in enumerate(specs):
        for b in specs[:i]:
            assert (a.key ^ b.key) & a.mask & b.mask, (a.name, b.name)
    bits = (2 * len(specs)).bit_length()
    table = [None] * (1 << bits)
    for spec in specs:
        at = simd_hash(spec.key, masks.index(spec.mask), bits)
        while table[at]:
            at = (at + 1) % len(table)
        table[at] = spec
    p(f"\n#define RCG_SIMD_HASH_BITS {bits}")
    p("\n/* Which bits of an encoding are not operands, for some gadget. */")
    p("static const uint32_t rcg_simd_masks[] = {")
    for mask in masks:
        p(f"    {mask:#010x},")
    p("};")
    p("\n/* The encodings that have a gadget. */")
    p("static const RCGSimd rcg_simd_table[1 << RCG_SIMD_HASH_BITS] = {")
    for i, spec in enumerate(table):
        if spec:
            p(f"    [{i}] = {{ {spec.key:#010x}, {masks.index(spec.mask)}, "
              f"{' | '.join(spec.flags) or 0}, "
              f"RCG_G_{spec.name.upper()} }},")
    p("};")


class AArch64(rcg.Target):
    """ The gadgets of an AArch64 target. """

    files = ("int", "cond", "load", "store", "atomic", "vmem", "simd", "shift",
             "fp")
    operands = {
        "pc": "offsetof(CPUARMState, pc)",
        "cf": "offsetof(CPUARMState, CF)",
        "vf": "offsetof(CPUARMState, VF)",
        "nf": "offsetof(CPUARMState, NF)",
        "zf": "offsetof(CPUARMState, ZF)",
        "exclusive_addr": "offsetof(CPUARMState, exclusive_addr)",
        "exclusive_val": "offsetof(CPUARMState, exclusive_val)",
        "event_register_hi": "offsetof(CPUARMState, event_register) >> 12",
        "event_register_lo": "offsetof(CPUARMState, event_register) & 0xfff",
        "fpcr": "offsetof(CPUARMState, vfp.fpcr)",
        "fpsr": "offsetof(CPUARMState, vfp.fpsr)",
        "qc": "offsetof(CPUARMState, vfp.qc)",
    }
    assumptions = (
        "offsetof(CPUARMState, VF) != offsetof(CPUARMState, CF) + 4",
        "offsetof(CPUARMState, NF) != offsetof(CPUARMState, CF) + 8",
        "offsetof(CPUARMState, ZF) != offsetof(CPUARMState, CF) + 12",
        "offsetof(CPUARMState, CF) > 4095",
    )
    body_class = Body
    word_names = ("d", "d2", "n", "m", "a", "imm", "sh", "nzcv", "xd", "xn",
                  "n2", "elt", "mask", "imm64")
    narrow = word_names[:-2]

    def gadgets(self):
        integer = list(integer_gadgets())
        yield from integer
        yield from cond_gadgets()
        yield from branch_gadgets()
        yield from fused_gadgets({spec.name: spec for spec in integer})
        yield from memory_gadgets()
        yield from atomic_gadgets()
        yield from simd_gadgets()

    def write(self, g):
        g.spec.body(g)

    def file(self, spec):
        return spec.file

    def write_table(self, out):
        super().write_table(out)
        p = lambda *a: print(*a, file=out)
        specs = list(self.gadgets())
        for prefix, names in (("ALU", [op.name for op in ALU_OPS]),
                              ("RRR", RRR_OPS), ("RR", RR_OPS),
                              ("MODE", MODES),
                              ("ATOMIC", [a[0] for a in ATOMICS])):
            p(f"\nenum {{")
            for name in names:
                p(f"    RCG_{prefix}_{name.upper()},")
            p("};")
        arrays = {}
        for spec in specs:
            if getattr(spec, "array", None):
                arrays.setdefault(spec.array, {})[spec.index] = spec.name
        p("\n/* The gadgets by what they do, or NULL: see rcg-gen.py. */")
        for name, items in arrays.items():
            dims = "".join(f"[{max(i[k] for i in items) + 1}]"
                           for k in range(len(next(iter(items)))))
            p(f"static const RCGGadget *const rcg_{name}{dims} = {{")
            for index, gadget in items.items():
                at = "".join(f"[{i}]" for i in index)
                p(f"    {at} = &rcg_gadgets[RCG_G_{gadget.upper()}],")
            p("};")
        p(f"static const RCGGadget *const rcg_fused_setter[] = {{")
        for name, form in FUSED:
            for bits in WIDTHS:
                name_i = f"{name}{'i' if form == 'i' else ''}{bits}"
                p(f"    &rcg_gadgets[RCG_G_{name_i.upper()}],")
        p("};")
        write_simd_table([spec for spec in specs if isinstance(spec, Simd)],
                         out)


if __name__ == "__main__":
    rcg.main(AArch64(), __doc__)
