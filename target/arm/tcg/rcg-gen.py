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
and its memory is behind a TLB.

Each gadget has a name, and a place in one of the arrays that the translator
picks from (Insn.array).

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


class AArch64(rcg.Target):
    """ The gadgets of an AArch64 target. """

    files = ("int", "cond", "load", "store", "atomic")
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
    }
    assumptions = (
        "offsetof(CPUARMState, VF) != offsetof(CPUARMState, CF) + 4",
        "offsetof(CPUARMState, NF) != offsetof(CPUARMState, CF) + 8",
        "offsetof(CPUARMState, ZF) != offsetof(CPUARMState, CF) + 12",
        "offsetof(CPUARMState, CF) > 4095",
    )
    body_class = Body
    word_names = ("d", "d2", "n", "m", "a", "imm", "sh", "nzcv", "mask",
                  "imm64")
    narrow = word_names[:-2]

    def gadgets(self):
        integer = list(integer_gadgets())
        yield from integer
        yield from cond_gadgets()
        yield from branch_gadgets()
        yield from fused_gadgets({spec.name: spec for spec in integer})
        yield from memory_gadgets()
        yield from atomic_gadgets()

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


if __name__ == "__main__":
    rcg.main(AArch64(), __doc__)
