# SPDX-License-Identifier: GPL-2.0-or-later
""" What the RCG generators of all targets share.

RCG, the rich code generator, runs a guest instruction under TCTI as one
gadget. A target's generator (rcg-gen.py in target/ARCH/tcg) says in tables
what gadgets there are, and writes their bodies with the classes here:

- Gadget is a gadget as the tables describe it: its name, its operand words
  and how it accesses guest memory.
- Body is a gadget's code as it is written. It has the accesses to guest
  memory and to env.
- Harness is how a gadget is entered, gets its words and leaves.
  TctiHarness is TCTI's way, and CheckHarness only lets check() look at the
  bodies.
- Target ties a generator's tables and bodies together. It writes the
  gadgets and a table of them for the translator, and checks them.

docs/devel/tcg-rcg.rst says how to add a target.
"""

import argparse
import copy
import os
import re
import sys

import tcti_memory

# The operand words that every target has, for an access to guest memory: the
# MemOpIdx, and the env offset of the MMU index's CPUTLBDescFast.
MEMORY_WORDS = ("oi", "tlb")

# The registers a gadget's operand words arrive in, in order, however the
# stream holds them, and so how many words it may take (RCG_MAX_WORDS in
# tcg/rcg-insn.h). They are none of x0-x4, which a slow path sets up as a
# helper's arguments before it is done with the words; a slow path that sets
# x5 or x6 too does so last.
WORD_REGS = ("x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12")

# What a body computes in: the address, the first and second operands, the
# result, and scratch.
ADDR, A, B, R, T = "x0", "x1", "x2", "x3", "x4"

# The memory templates' output: the TLB addend after a fast path, and the
# value after a load's slow path.
OUT = tcti_memory.TMP[1]

# Loads by width: the plain access, from [addr, addend]; the ordered one
# (LDAPR), from the host address, which the template leaves in OUT; the one
# that sign-extends to 64 bits; and the cputlb helpers for the slow path,
# zero- and sign-extending. The first two zero-extend.
LOADS = {
    8:  ("ldrb {w}, [{addr}, {out}]", "ldaprb {w}, [{out}]",
         "ldrsb {x}, [{addr}, {out}]", "helper_ldub_mmu", "helper_ldsb_mmu"),
    16: ("ldrh {w}, [{addr}, {out}]", "ldaprh {w}, [{out}]",
         "ldrsh {x}, [{addr}, {out}]", "helper_lduw_mmu", "helper_ldsw_mmu"),
    32: ("ldr {w}, [{addr}, {out}]",  "ldapr {w}, [{out}]",
         "ldrsw {x}, [{addr}, {out}]", "helper_ldul_mmu", "helper_ldsl_mmu"),
    64: ("ldr {x}, [{addr}, {out}]",  "ldapr {x}, [{out}]",
         "ldr {x}, [{addr}, {out}]",  "helper_ldq_mmu",  "helper_ldq_mmu"),
}
# Stores by width: the plain access, the ordered one (STLR), and the helper.
STORES = {
    8:  ("strb {w}, [{addr}, {out}]", "stlrb {w}, [{out}]", "helper_stb_mmu"),
    16: ("strh {w}, [{addr}, {out}]", "stlrh {w}, [{out}]", "helper_stw_mmu"),
    32: ("str {w}, [{addr}, {out}]",  "stlr {w}, [{out}]",  "helper_stl_mmu"),
    64: ("str {x}, [{addr}, {out}]",  "stlr {x}, [{out}]",  "helper_stq_mmu"),
}
# The name of the low width bits of a V register.
V_NAMES = {8: "b", 16: "h", 32: "s", 64: "d", 128: "q"}
# The instruction that reverses the bytes of the low width bits.
BSWAPS = {16: "rev16 {w}, {w}", 32: "rev {w}, {w}", 64: "rev {x}, {x}"}

ARM_INVERT = {"eq": "ne", "ne": "eq", "cs": "cc", "cc": "cs", "lo": "hs",
              "hs": "lo", "mi": "pl", "pl": "mi", "vs": "vc", "vc": "vs",
              "hi": "ls", "ls": "hi", "ge": "lt", "lt": "ge", "gt": "le",
              "le": "gt"}


def w(reg):
    """ The 32-bit view of an x register. """
    return "w" + reg[1:]


class Gadget:
    """ A gadget as a target's tables describe it. A target subclasses this,
    or fills in one:

    name     what rcg_gadget_ is followed by in the function's name
    words    the names of its operand words, no two the same, in the order
             that the translator's table has them in
    loads, stores  whether it accesses guest memory: then "oi" and "tlb" are
             among its words
    ordered  whether it is the twin of the gadget just before it that keeps
             the guest's memory order with LDAPR and STLR, for a guest whose
             order needs only that; see tcg_gen_rich_mo(). Its name is the
             other's with "_ord", and its words are the same.
    branches whether its body ends with Body.branch(). Target then makes a
             second one from it, <name>_jumps, which also jumps each way: see
             tcg_gen_rich_br().
    has_table  whether 16 bytes follow its words in the stream, for
             Body.load_table()
    pure     whether all it does is write the globals that the translator
             names, so that TCG can drop it if nothing reads them
    first    for a gadget that joins two instructions, the Gadget of the
             first, whose words it starts with: see rcg_gen_join() in
             tcg/rcg-insn.h. For any two in a row, see Pair.
    """

    ordered = False
    loads = stores = False
    branches = False
    has_table = False
    pure = False
    first = None

    # Whether it is what Target makes of a gadget that branches.
    jumps = False

    def __init__(self, name, words, **kw):
        self.name = name
        self.words = words
        for k, v in kw.items():
            assert hasattr(Gadget, k), k
            setattr(self, k, v)

    @property
    def accesses_memory(self):
        return self.loads or self.stores

    @property
    def own_words(self):
        """ The words that are not those of first. """
        return self.words[len(self.first.words) if self.first else 0:]

    def stream(self, narrow):
        """ How its words go in the stream, which rcg_pack_words() must
        match: a list of stream words, each a tuple of the words it holds. A
        gadget that accesses guest memory has its narrow words, those that
        always fit in 32 bits with their sign, two to a stream word, the
        first in the low half, then an odd one out alone, then each of the
        others alone, and then "oi", which only its slow path loads. Any other
        gadget has each word alone. One that joins two instructions has the
        words of the first as that has them, then its own, each alone. """
        if self.first:
            assert self.words[:len(self.first.words)] == self.first.words
            return [*self.first.stream(narrow),
                    *((word,) for word in self.own_words)]
        assert ("tlb" in self.words) == self.accesses_memory, self.name
        if not self.accesses_memory:
            return [(word,) for word in self.words]
        few = [word for word in self.words if word in narrow and word != "oi"]
        return ([tuple(few[i:i + 2]) for i in range(0, len(few), 2)] +
                [(word,) for word in self.words if word not in narrow] +
                [("oi",)])


class Pair(Gadget):
    """ The gadget for first and then second, each a Gadget: rcg_gen_pair()
    puts it in the place of theirs. Its body is theirs, one after the other,
    and its words are theirs, those of second with SECOND before their names.
    Either may fault, but must not raise anything else, branch or have a
    table. """

    SECOND = "2"

    def __init__(self, first, second):
        for spec in (first, second):
            assert not (spec.branches or spec.has_table or spec.pure or
                        spec.first), spec.name
        self.first = first
        self.second = second
        self.name = f"{first.name}_{second.name}"
        self.words = [*first.words, *(self.SECOND + w for w in second.words)]
        self.loads = first.loads or second.loads
        self.stores = first.stores or second.stores
        self.ordered = first.ordered or second.ordered

    def stream(self, narrow):
        return [*self.first.stream(narrow),
                *(tuple(self.SECOND + word for word in words)
                  for words in self.second.stream(narrow))]


class Harness:
    """ How a gadget is entered, how it gets its operand words and how it
    leaves: the part of a gadget that differs between the ways RCG's gadgets
    can run. Each way subclasses this.

    env is the register that holds env. A gadget's body may use the
    registers of scratch, and keeps every other register. It passes retaddr
    to a cputlb helper as the return address the helper unwinds from, and
    keeps what it needs across that call with save and restore. getpc holds
    the address of tcti_call_return_address, from which a helper that may
    raise reads GETPC(): TCTI's call gadget stores retaddr there before
    each call. """

    env = "x14"
    retaddr = "x28"
    getpc = "x25"
    save = tcti_memory.C_CALL_PROLOGUE
    restore = tcti_memory.C_CALL_EPILOGUE
    scratch = (*(f"x{n}" for n in range(14)), *tcti_memory.TMP)

    def enter(self, stream):
        """ The lines that load the gadget's operand words into their
        registers: stream holds, for each of the gadget's stream words, the
        registers of its words, or None for one that only a slow path
        needs: see load_cold(). """
        raise NotImplementedError

    def leave(self):
        """ The lines that end the gadget, going on to what follows it. """
        raise NotImplementedError

    def load_cold(self, reg, index, nb):
        """ The line in a slow path that loads the gadget's stream word
        index, of nb, into reg. """
        raise NotImplementedError

    def rewind(self, nb):
        """ The lines in a slow path, after save, that make retaddr what it
        would be nb stream words earlier, until restore. """
        raise NotImplementedError

    def load_table(self, qreg):
        """ The lines that load a gadget's table (Gadget.has_table), after
        its words in the stream, into qreg. """
        raise NotImplementedError

    def branch(self, arm, labels):
        """ The lines that make the gadget go on at its target instead, if
        the host's condition arm holds. labels are numeric labels reserved
        for these lines, so they cannot clash with those of a load in the
        same body. """
        raise NotImplementedError

    def jumps(self, arm, labels):
        """ The lines on the way through and the slow-path lines of a branch
        if arm holds that also makes the jump to the next TB each way (see
        tcg_gen_rich_br()), with labels as for branch(). """
        raise NotImplementedError

    def assemble(self, stream, hot, cold, table):
        """ The whole gadget, from the stream words' registers, the body's
        lines on the way through and its slow paths. table is the slice of
        hot that loads the gadget's table, or None if it has none. """
        return [*self.enter(stream), *hot, *self.leave(), *cold]


class CheckHarness(Harness):
    """ A harness that only marks where a gadget is entered, branches and
    leaves, so that
    Target.check() can render every body without building it. """

    def enter(self, stream):
        return ["// enter: " + ", ".join(r for regs in stream if regs
                                         for r in regs)]

    def leave(self):
        return ["// leave"]

    def load_cold(self, reg, index, nb):
        return f"// {reg} = word {index} of {nb}"

    def rewind(self, nb):
        return [f"// rewind by {nb}"]

    def load_table(self, qreg):
        return [f"ldr {qreg}, [x28]"]

    def branch(self, arm, labels):
        return [f"// branch if {arm}"]

    def jumps(self, arm, labels):
        return [f"// jumps if {arm}"], []


class TctiHarness(Harness):
    """ TCTI's streams: tcg_out_rich() writes a gadget's address, then its
    operand words, in the gadget's stream words. The gadget loads the words
    first, so x28, the return address its slow paths pass or store, points
    past them.

    jumps_start is the gadget that the code each way of a branch must start
    with for the gadgets of jumps() to be used, a key of JUMPS_STARTS:
    "addi_env_goto_tb" where a target adds to its pc before a goto_tb,
    "addi32_env_goto_tb" where that is a 32-bit register, or "goto_tb" where
    it does not touch the pc. """

    # As the translator knows them: enum RCGJumpsStart in
    # tcg/tcg-op-common.h.
    JUMPS_STARTS = {
        "addi_env_goto_tb": "RCG_JUMPS_ADDI_GOTO_TB",
        "addi32_env_goto_tb": "RCG_JUMPS_ADDI32_GOTO_TB",
        "goto_tb": "RCG_JUMPS_GOTO_TB",
    }

    def __init__(self, jumps_start="addi_env_goto_tb"):
        assert jumps_start in self.JUMPS_STARTS, jumps_start
        self.jumps_start = jumps_start

    def enter(self, stream):
        # The first load moves x28 past all the words, and the others count
        # back from there. A stream word with two words takes a LDPSW, and
        # those with one each, which are next to each other, share a LDP.
        loads = []
        i = 0
        while i < len(stream):
            if stream[i] is None:
                i += 1
            elif len(stream[i]) == 2:
                loads.append((i, "ldpsw", stream[i]))
                i += 1
            elif i + 1 < len(stream) and stream[i + 1] and \
                    len(stream[i + 1]) == 1:
                loads.append((i, "ldp", stream[i] + stream[i + 1]))
                i += 2
            else:
                loads.append((i, "ldr", stream[i]))
                i += 1
        lines = []
        for at, insn, regs in loads:
            if lines:
                where = f"[x28, #{(at - len(stream)) * 8}]"
            else:
                assert at == 0
                where = f"[x28], #{len(stream) * 8}"
            lines.append(f"{insn} {', '.join(regs)}, {where}")
        return lines

    def leave(self):
        return ["ldr x27, [x28], #8", "br x27"]

    def load_cold(self, reg, index, nb):
        return f"ldr {reg}, [x28, #{(index - nb) * 8}]"

    def rewind(self, nb):
        return [f"sub x28, x28, #{nb * 8}"]

    def load_table(self, qreg):
        # Once the words are loaded, x28 points at the table, and this load
        # moves it past. A slow path taken before the load sees x28 still
        # inside this instruction's stream, as in any other gadget.
        return [f"ldr {qreg}, [x28], #16"]

    def branch(self, arm, labels):
        # tcg_out_rich_br() writes the target after the words. Branching,
        # rather than a CSEL into x28, lets the gadgets that follow run
        # ahead on the predicted path instead of waiting for the condition.
        skip = labels[0]
        return ["ldr x27, [x28], #8", f"b.{ARM_INVERT[arm]} {skip}f",
                "mov x28, x27", f"{skip}:"]

    def jumps(self, arm, labels):
        # tcti_join_rich_br() swaps this gadget in for the one that only
        # branches when the code at the target and the code after the target
        # word in the stream both start with a jumps_start gadget. This one
        # skips that gadget's address and does its work for the way it goes,
        # and each way leaves by a separate branch.
        taken, past, past_taken = labels[:3]
        hot = ["ldr x27, [x28], #8", f"b.{arm} {taken}f",
               "add x28, x28, #8", *self._goto_tb(past)]
        cold = [f"{taken}:", "add x28, x27, #8", *self._goto_tb(past_taken),
                *self.leave()]
        return hot, cold

    def _goto_tb(self, label):
        """ What a jumps_start gadget of tcti-gadget-gen.py does after its
        address: add the immediate to the env slot, if it does, then go on at
        the target word unless an exit is requested, in which case at the
        exit_tb after it. """
        env, add = self.env, []
        if self.jumps_start != "goto_tb":
            r = w if self.jumps_start == "addi32_env_goto_tb" else str
            add = ["ldp x1, x2, [x28], #16",
                   f"ldr {r('x3')}, [{env}, x1]",
                   f"add {r('x3')}, {r('x3')}, {r('x2')}",
                   f"str {r('x3')}, [{env}, x1]"]
        return [*add,
                f"ldr w4, [{env}, %[exit_ofs]]",
                "ldr x27, [x28], #8",
                f"tbnz w4, #31, {label}f",
                "mov x28, x27",
                f"{label}:"]

    def assemble(self, stream, hot, cold, table):
        # A body with no slow path that leaves x27 and x28 alone, a table
        # load aside, loads the next gadget's address before its body, as
        # tcti-gadget-gen.py's simple() does, so the dispatch target is
        # known sooner: like another word, or after the table, which comes
        # before that address in the stream.
        load = hot[table] if table else []
        rest = hot[:table.start] + hot[table.stop:] if table else hot
        if cold or any(re.search(r"\b[xw]2[78]\b", line) for line in rest):
            return super().assemble(stream, hot, cold, table)
        if table:
            return [*self.enter(stream), *load, "ldr x27, [x28], #8", *rest,
                    "br x27"]
        return [*self.enter([*stream, ("x27",)]), *rest, "br x27"]


def _registers(line):
    """ The registers that a line of assembly writes, and those it reads,
    vector registers by their Q name. """
    def names(text):
        return {("x" if m[1] in "wx" else "q") + m[2]
                for m in re.finditer(r"\b([wxqvdshb])(\d+)\b", text)}

    if line.startswith(".inst"):
        # Its comment says it: "// q2 = q0, q1".
        writes, _, reads = line.partition("//")[2].partition("=")
        return names(writes), names(reads)
    if line.endswith(":") or line.startswith((".", "//")):
        return set(), set()
    insn, _, operands = line.partition(" ")
    if insn.startswith(("st", "cmp", "cmn", "tst", "ccm", "b", "cb", "tb",
                        "dmb", "fcmp", "fccmp")) and insn not in (
                            "tbl", "bfi", "bfxil", "bic", "bsl", "bif", "bit",
                            "bics"):
        return set(), names(operands)
    parts = operands.split(",", 2 if insn.startswith("ldp") else 1)
    writes = names(",".join(parts[:-1])) if len(parts) > 1 else names(operands)
    reads = names(parts[-1]) if len(parts) > 1 else set()
    if insn in ("bfi", "bfxil", "movk", "bsl", "bif", "bit", "ins") or \
            "[" in ",".join(parts[:-1]):
        reads |= writes
    return writes, reads


class Body:
    """ A gadget body as it is written: the lines on the way through (hot),
    and the slow paths, which go after the gadget's end and branch back
    (cold). A target subclasses it with what its bodies have in common.

    helper_prefix is what a C helper of the target's has before its name,
    which HELPER() gives it; those of cputlb have none. """

    helper_prefix = ""

    def __init__(self, spec, harness, narrow):
        self.spec = spec
        self.h = harness
        self.narrow = narrow
        self.env = harness.env
        # What is before the names of the words of the instruction that the
        # body is at, which is spec, and how many stream words are after them.
        self.prefix = ""
        self.rest = 0
        if isinstance(spec, Pair):
            # The MemOpIdx is loaded on the slow paths alone.
            words = [word for word in spec.words if not word.endswith("oi")]
        else:
            words = spec.words
        assert len(words) <= len(WORD_REGS), spec.name
        self.word_regs = dict(zip(words, WORD_REGS))
        # Whether the body has "oi" in its register: see _memop().
        self.wants_oi = False
        self.hot = []
        self.cold = []
        self.label = 0
        self.used = set()
        self.reads = set()
        self.table = None
        # Where in hot a slow path rejoins it (a label or an index), and what
        # it has kept or set.
        self.joins = []

    def begin(self, prefix, spec, rest):
        """ Starts the body of one of a Pair's two gadgets, spec. """
        self.prefix, self.spec, self.rest = prefix, spec, rest
        self.used = set()

    def set_aside(self, label):
        """ Moves the body so far behind label, among the slow paths, to
        write a faster way through that branches there before it has written
        anything. """
        self.check_joins()
        self.cold = [f"{label}:", *self.hot, *self.h.leave(), *self.cold]
        self.hot, self.joins, self.used = [], [], set()

    def word(self, name):
        self.wants_oi |= name == "oi"
        return self.word_regs[self.prefix + name]

    def load_table(self, qreg):
        """ qreg = the gadget's table (Gadget.has_table), after any access
        to guest memory, whose slow path need not keep vector registers. """
        lines = self.h.load_table(qreg)
        self.table = slice(len(self.hot), len(self.hot) + len(lines))
        self.emit(*lines)

    def emit(self, *lines):
        self.hot.extend(lines)

    def define(self, *regs):
        """ Notes that regs hold values from here on, which the slow paths
        that follow must keep. read_env() and load() do this themselves. What
        emit() puts in a register needs it if it is still used after an
        access to guest memory: check() finds where it is missing. """
        self.used.update(regs)

    def lines(self):
        """ The whole gadget. """
        layout = self.spec.stream(self.narrow)
        assert sorted(sum(layout, ())) == sorted(self.spec.words), \
            self.spec.name
        stream = [None if words[0].endswith("oi") and not self.wants_oi else
                  tuple(self.word_regs[word] for word in words)
                  for words in layout]
        return self.h.assemble(stream, self.hot, self.cold, self.table)

    def _labels(self):
        self.label += 2
        return str(self.label - 1), str(self.label)

    def _save(self, keep):
        """ The harness's save and restore, also keeping the registers of
        keep across the call. """
        keep = sorted(set(keep), key=lambda r: int(r[1:]))
        if len(keep) % 2:
            keep.append("xzr")
        pairs = list(zip(keep[::2], keep[1::2]))
        save = [*self.h.save, *(f"stp {a}, {b}, [sp, #-16]!" for a, b in pairs),
                *(self.h.rewind(self.rest) if self.rest else [])]
        restore = [*(f"ldp {a}, {b}, [sp], #16" for a, b in reversed(pairs)),
                   *self.h.restore]
        return save, restore

    def _save_live(self, results=()):
        """ _save() of the registers defined so far and the words. results are
        the registers that the slow path sets, as the fast path does. """
        keep = self.used | {reg for word, reg in self.word_regs.items()
                            if word.startswith(self.prefix)}
        self.joins.append((len(self.hot), keep | set(results)))
        return self._save(keep)

    def check_reads(self):
        """ Checks that the way through reads no register that nothing has
        written: neither it, nor the harness, nor a slow path that has come
        back by then. """
        written = {*self.word_regs.values(), self.env, "x15", "x25", "x28"}
        cold = set().union(*(_registers(line)[0] for line in self.cold))
        for line in self.hot:
            writes, reads = _registers(line)
            if line.endswith(":"):
                written |= cold
            assert reads <= written, (self.spec.name, line, reads - written)
            written |= writes

    def check_joins(self):
        """ Checks that no register is written before a slow path that does
        not keep it and read after it. """
        lines = [_registers(line) for line in self.hot]
        for at, keep in self.joins:
            if isinstance(at, str):
                if at not in self.hot:
                    continue
                at = self.hot.index(at)
            lost = set().union(*(w for w, _ in lines[:at])) - keep
            for writes, reads in lines[at:]:
                assert not lost & reads, (self.spec.name, lost & reads)
                lost -= writes

    def _store_barrier(self):
        """ The ordered twin's DMB ISHST before a store, or nothing. """
        return ["dmb ishst"] if self.spec.ordered else []

    def _memop(self):
        """ The line that puts the MemOpIdx in a helper's argument, from the
        stream, so that the way through need not load it. """
        layout = self.spec.stream(self.narrow)
        return self.h.load_cold("{}", layout.index(("oi",)), len(layout))

    def c_symbol(self, helper):
        """ The assembler's name of a C helper. """
        prefix = "" if helper.endswith("_mmu") else self.helper_prefix
        return f"_{prefix}{helper}"

    def read_env(self, dest, word, bits=64):
        """ dest = the bits bits (32 or 64) of env at the offset that word
        holds, or that an operand like "%[pc]" is. A 32-bit value is
        zero-extended. """
        at = word if word.startswith("%[") else self.word(word)
        self.emit(f"ldr {dest if bits == 64 else w(dest)}, [{self.env}, {at}]")
        self.define(dest)
        self.reads.add(word)

    def write_env(self, value, word, bits=64):
        """ The bits bits of value to env at word's offset, as read_env(). """
        at = word if word.startswith("%[") else self.word(word)
        op = {8: "strb", 16: "strh"}.get(bits, "str")
        self.emit(f"{op} {value if bits == 64 else w(value)}, "
                  f"[{self.env}, {at}]")

    def _check_alignment(self, addr, size, align, miss):
        """ With align, sends an access of size bytes at an address that is
        not a multiple of size to the slow path, whose helper raises the
        fault that the MemOpIdx asks for. """
        if align and size > 1:
            self.emit(f"tst {addr}, #{size - 1}", f"b.ne {miss}f")

    def load(self, dest, addr, width, signed=False, bswap=False,
             align=False):
        """ dest = the width bits of guest memory at addr, extended to 64
        bits. bswap is for a guest of the other endianness than the host;
        its MemOpIdx must say so too, as the helper returns the value already
        swapped. align says that a misaligned access must fault. """
        ordered = self.spec.ordered
        plain, ldapr, ldrs, helper, helper_s = LOADS[width]
        names = {"w": w(dest), "x": dest, "addr": addr, "out": OUT}
        fast_signed = signed and not ordered and not bswap and width < 64
        access = [(ldapr if ordered else ldrs if fast_signed else
                   plain).format(**names)]
        if bswap and width > 8:
            access.append(BSWAPS[width].format(**names))
        if signed and not fast_signed and width < 64:
            access.append(f"sxt{ {8: 'b', 16: 'h', 32: 'w'}[width] } "
                          f"{dest}, {w(dest)}")
        miss, join = self._labels()
        size = width // 8
        self._check_alignment(addr, size, align, miss)
        self.emit(*tcti_memory.load_fast_path(
            access, addr=addr, ordered=size if ordered else None,
            miss_label=miss, env=self.env, tlb=self.word("tlb"),
            cmp_operand="tlb_cmp_read", size=size))
        self.emit(f"{join}:")
        save, restore = self._save_live([dest])
        self.cold += [
            *tcti_memory.load_slow_path(
                helper_s if signed else helper, self._memop(), addr=addr,
                ordered=size if ordered else None, miss_label=miss,
                env=self.env, retaddr=self.h.retaddr, save=save,
                restore=restore),
            f"mov {dest}, {OUT}",
            f"b {join}b",
        ]
        self.define(dest)

    def store(self, value, addr, width, bswap=False, align=False):
        """ The width bits of value to guest memory at addr, with bswap and
        align as for load(). """
        ordered = self.spec.ordered
        plain, stlr, helper = STORES[width]
        names = {"w": w(value), "x": value, "addr": addr, "out": OUT}
        access = []
        if bswap and width > 8:
            # The lookup is done with the first of its registers by then.
            tmp = tcti_memory.TMP[0]
            swap = BSWAPS[width].split(",")[0].format(w=w(tmp), x=tmp)
            access.append(f"{swap}, {value if width == 64 else w(value)}")
            names.update(w=w(tmp), x=tmp)
        access.append((stlr if ordered else plain).format(**names))
        miss, join = self._labels()
        size = width // 8
        self._check_alignment(addr, size, align, miss)
        self.emit(*tcti_memory.store_fast_path(
            access, addr=addr, ordered=size if ordered else None,
            miss_label=miss, env=self.env, tlb=self.word("tlb"),
            cmp_operand="tlb_cmp_write", size=size))
        self.emit(f"{join}:")
        save, restore = self._save_live()
        self.cold += [
            *tcti_memory.store_slow_path(
                helper, self._memop(), w(value) if width < 64 else value,
                addr=addr, ordered=size if ordered else None,
                miss_label=miss, env=self.env, retaddr=self.h.retaddr,
                save=save, restore=restore),
            f"b {join}b",
        ]

    def _pair_fast_path(self, insn, a, b, addr, size, aligned):
        """ The fast path of a 16- or 32-byte access (size) to guest memory
        at addr: one TLB lookup for all of it, then insn, LDP or STP, of a
        and b. aligned says the access must be on a size-byte boundary: one
        that is not goes to the slow path. The ordered twin puts DMB ISHLD
        after a load, past join, so that it covers the slow path too, and
        DMB ISHST before a store, which a store's slow path must repeat
        before its helper call. Returns miss and join: the caller writes
        the slow path, from miss, and branches back to join. """
        assert insn in ("ldp", "stp")
        out = OUT
        miss, join = self._labels()
        write = insn == "stp"
        if aligned:
            self.emit(f"tst {addr}, #{size - 1}", f"b.ne {miss}f")
        self.emit(*tcti_memory.create_tlb_fastpath(
            is_write=write, size=size, addr=addr, miss_label=miss,
            env=self.env, tlb=self.word("tlb"),
            cmp_operand="tlb_cmp_write" if write else "tlb_cmp_read"),
                  f"add {out}, {out}, {addr}",
                  *(self._store_barrier() if write else []),
                  f"{insn} {a}, {b}, [{out}]",
                  f"{join}:")
        if not write and self.spec.ordered:
            self.emit("dmb ishld")
        return miss, join

    def _call(self, helper, args, called=(), after=(), results=()):
        """ The lines of a slow path's call of helper, between the
        harness's save and restore (see _save_live()). x0 is env; args are
        the lines that set the other arguments, and anything else that must
        come right before the call. called are the lines right after the
        call, and after the lines after the restore. results are as for
        _save_live(). """
        save, restore = self._save_live(results)
        return [*save, f"mov x0, {self.env}", *args,
                f"bl {self.c_symbol(helper)}", *called, *restore, *after]

    def load128(self, lo, hi, addr, aligned):
        """ lo and hi = the 16 bytes of guest memory at addr, with one
        LDP, as in TCTI's qemu_ld_i128 gadgets. That is single-copy
        atomic if it is aligned and the host has LSE2, which
        tcg_rich_access() requires for a MemOp that asks for it. aligned
        says the access must be on a 16-byte boundary: one that is not goes
        to the helper, which raises the fault. The ordered twin orders it
        before what follows with DMB ISHLD, as those gadgets do. """
        t, out, page = tcti_memory.TMP
        miss, join = self._pair_fast_path("ldp", lo, hi, addr, 16, aligned)
        self.cold += [
            f"{miss}:",
            f"mov {out}, {addr}",
            *self._call("helper_ld16_mmu",
                        [f"mov x1, {out}", self._memop().format("x2"),
                         f"mov x3, {self.h.retaddr}"],
                        # Int128 comes back in x0 and x1, which the restore
                        # may reload.
                        called=[f"mov {t}, x0", f"mov {page}, x1"],
                        after=[f"mov {lo}, {t}", f"mov {hi}, {page}"],
                        results=[lo, hi]),
            f"b {join}b",
        ]
        self.define(lo, hi)

    def store128(self, lo, hi, addr, aligned):
        """ The 16 bytes of lo and hi to guest memory at addr, the reverse
        of load128(), with one STP; the ordered twin puts DMB ISHST before
        it. """
        t, out, page = tcti_memory.TMP
        miss, join = self._pair_fast_path("stp", lo, hi, addr, 16, aligned)
        self.cold += [
            f"{miss}:",
            # Out of the way of the helper's arguments.
            f"mov {t}, {addr}",
            f"mov {out}, {lo}",
            f"mov {page}, {hi}",
            *self._call("helper_st16_mmu",
                        [f"mov x1, {t}", f"mov x2, {out}", f"mov x3, {page}",
                         self._memop().format("x4"),
                         f"mov x5, {self.h.retaddr}",
                         *self._store_barrier()]),
            f"b {join}b",
        ]

    def load_v(self, regs, addr, width):
        """ The width bits of guest memory at addr, zero-extended, to a V
        register, or to each of two the width bits after those of the one
        before. regs are their numbers. One TLB lookup is for all; the slow
        path makes an access for each. For guests whose memory order needs
        no ordered twin, and not where an access of 16 bytes has to be
        single-copy atomic. """
        assert not self.spec.ordered, self.spec.name
        out, names = OUT, [f"{V_NAMES[width]}{n}" for n in regs]
        miss, join = self._v_fast_path("ld", names, addr, width)
        wide = width == 128
        oi, env, hi = "x24", tcti_memory.TMP[0], "x1"

        def result(n, lo, hi):
            return ([f"fmov d{n}, {lo}"] +
                    ([f"mov v{n}.d[1], {hi}"] if wide else []))

        helper = "helper_ld16_mmu" if wide else LOADS[width][3]
        call = [f"mov x0, {env}", f"mov x2, {oi}",
                f"mov x3, {self.h.retaddr}", f"bl _{helper}"]
        save, restore = self._save_live([f"q{n}" for n in regs])
        # The registers of TMP are callee-saved. V registers are not.
        self.cold += [f"{miss}:", f"mov {out}, {addr}",
                      self._memop().format(oi), *save,
                      f"mov {env}, {self.env}", f"mov x1, {out}", *call]
        if len(regs) == 2:
            self.cold += ["stp x0, x1, [sp, #-16]!",
                          f"add x1, {out}, #{width // 8}", *call,
                          *result(regs[1], "x0", hi),
                          "ldp x0, x1, [sp], #16"]
        self.cold += [*result(regs[0], "x0", hi), *restore, f"b {join}b"]

    def store_v(self, regs, addr, width):
        """ The width bits of one or two V registers to guest memory at addr,
        the reverse of load_v(). """
        assert not self.spec.ordered, self.spec.name
        out, names = OUT, [f"{V_NAMES[width]}{n}" for n in regs]
        miss, join = self._v_fast_path("st", names, addr, width)
        wide = width == 128
        oi, env = "x24", tcti_memory.TMP[0]
        helper = "helper_st16_mmu" if wide else STORES[width][2]

        def call(n):
            return [f"fmov x2, d{n}",
                    *([f"mov x3, v{n}.d[1]"] if wide else []),
                    f"mov x0, {env}", f"mov x{4 if wide else 3}, {oi}",
                    f"mov x{5 if wide else 4}, {self.h.retaddr}",
                    f"bl _{helper}"]

        save, restore = self._save_live()
        self.cold += [f"{miss}:", f"mov {out}, {addr}",
                      self._memop().format(oi), *save, f"mov {env}, {self.env}"]
        if len(regs) == 2:
            self.cold += [f"str q{regs[1]}, [sp, #-16]!", f"mov x1, {out}",
                          *call(regs[0]), f"ldr q{regs[1]}, [sp], #16",
                          f"add x1, {out}, #{width // 8}", *call(regs[1])]
        else:
            self.cold += [f"mov x1, {out}", *call(regs[0])]
        self.cold += [*restore, f"b {join}b"]

    def _v_fast_path(self, insn, names, addr, width):
        """ The fast path of load_v() and store_v(). Returns miss and join,
        as _pair_fast_path(). """
        miss, join = self._labels()
        write = insn == "st"
        self.emit(*tcti_memory.create_tlb_fastpath(
            is_write=write, size=width // 8 * len(names), addr=addr,
            miss_label=miss, env=self.env, tlb=self.word("tlb"),
            cmp_operand="tlb_cmp_write" if write else "tlb_cmp_read"))
        if len(names) == 2:
            self.emit(f"add {OUT}, {OUT}, {addr}",
                      f"{insn}p {names[0]}, {names[1]}, [{OUT}]")
        else:
            self.emit(f"{insn}r {names[0]}, [{addr}, {OUT}]")
        self.emit(f"{join}:")
        return miss, join

    def call_helper(self, slow, join, helper, args, store=(), keep=(),
                    raises=False, result=None):
        """ Adds a slow path at the label slow that calls the C function
        helper(env, ...) and branches back to join. args are the lines that
        set x1 onward, and store lines before them. It keeps the registers in
        keep across the call, and with result leaves what the helper returns
        in that register. raises says that the helper may raise an exception:
        it finds GETPC() at the address in the harness's getpc, as after
        TCTI's call gadget. """
        save, restore = self._save(keep)
        self.joins.append((f"{join}:", {*keep, result} - {None}))
        getpc = [f"str {self.h.retaddr}, [{self.h.getpc}]"] if raises else []
        t = tcti_memory.TMP[0]
        self.cold += [f"{slow}:", *getpc, *store, *save, f"mov x0, {self.env}",
                      *args, f"bl {self.c_symbol(helper)}",
                      *([f"mov {t}, x0"] if result else []),
                      *restore,
                      *([f"mov {result}, {t}"] if result else []),
                      f"b {join}b"]

    def lookup_tb(self, pc, flags, cs_base=None):
        """ Goes on with the TB for the guest's pc in the x register pc, as
        TCTI's lookup_tb_predict gadget does for any target, but with what
        that one gets from tcg_lookup_key known: the state's flags are the
        32-bit word at flags, an operand like "%[flags]", of env, or a word
        of the gadget with that name. So is its cs_base, which without it is
        always 0. The gadget's words end with LOOKUP_WORDS. Either
        tcg_lookup_key.own names it, or the translator emits it with an
        exit_tb after it, which only makes the TB end there. The pc is in env
        already, for the helper. Clobbers all of the registers for values, and
        the words before LOOKUP_WORDS. """
        assert self.spec.words[-len(LOOKUP_WORDS):] == LOOKUP_WORDS, \
            self.spec.name
        helper, level, mask, code = (self.word(x) for x in LOOKUP_WORDS)
        state = [self.word(x) for x in (flags, cs_base) if x in self.word_regs]
        used = {pc, helper, level, mask, code, *state}
        free = iter(r for r in self.h.scratch if r not in used)
        tb, h, t, t2, jc, entry, cflags = (next(free) for _ in range(7))
        cflags = w(cflags)
        second, hit, wrong, miss = (*self._labels(), *self._labels())
        done, _ = self._labels()
        if state:
            flags_reg = w(state[0])
        else:
            flags_reg = w(next(free))
            self.emit(f"ldr {flags_reg}, [{self.env}, {flags}]")

        def way(fail):
            return [f"ldp {tb}, {t}, [{entry}, %[jc_array]]",
                    f"cbz {tb}, {fail}f", f"cmp {t}, {pc}", f"b.ne {fail}f",
                    *([f"ldr {t}, [{tb}, %[tb_cs_base]]",
                       f"cmp {t}, {self.word(cs_base)}", f"b.ne {fail}f"]
                      if cs_base else []),
                    f"ldp {w(t)}, {w(t2)}, [{tb}, %[tb_flags]]",
                    f"cmp {w(t)}, {flags_reg}",
                    f"ccmp {w(t2)}, {cflags}, #0, eq", f"b.ne {fail}f"]

        self.emit(
            f"mov {h}, %[cflags_ofs]", f"ldr {cflags}, [{self.env}, {h}]",
            f"mov {jc}, %[jc_ofs]", f"ldr {jc}, [{self.env}, {jc}]",
            # Breakpoints, and the log bits that want each TB
            f"mov {h}, %[bp_ofs]", f"ldr {h}, [{self.env}, {h}]",
            f"ldr {w(t)}, [{level}]", f"tst {w(t)}, {w(mask)}",
            f"ccmp {h}, #0, #0, eq", f"b.ne {miss}f",
            # tb_jmp_cache_hash_func(), whose entry has a partner beside it
            f"eor {t}, {pc}, {pc}, lsr %[hash_shift]",
            f"lsr {h}, {t}, %[hash_shift]", f"and {h}, {h}, %[hash_page]",
            f"and {t}, {t}, %[hash_addr]", f"orr {h}, {h}, {t}",
            f"add {entry}, {jc}, {h}, lsl #4",
            *way(second), f"{hit}:",
            f"mov {w(h)}, #1", f"strb {w(h)}, [{self.env}, %[io_ofs]]",
            f"ldr {t}, [{tb}, %[tb_code]]", f"cmp {t}, {code}",
            f"b.ne {wrong}f",
            # Into the TB past its exit check: see tcti-gadget-gen.py's
            # tb_entry(). The CPU gets here with the code of the last time.
            f"mov x28, {code}",
            f"ldr {w(h)}, [{self.env}, %[exit_ofs]]",
            f"tbnz {w(h)}, #31, {done}f",
            f"tbnz {cflags}, %[icount_bit], {done}f",
            "add x28, x28, %[exit_check_size]", f"{done}:")
        self.cold += [
            f"{second}:", f"eor {h}, {h}, #1",
            f"add {entry}, {jc}, {h}, lsl #4", *way(miss), f"b {hit}b",
            f"{wrong}:", f"str {t}, [x28, #-8]",
            f"mov x28, {t}", f"ldr {w(h)}, [{self.env}, %[exit_ofs]]",
            f"tbnz {w(h)}, #31, {done}b",
            f"tbnz {cflags}, %[icount_bit], {done}b",
            "add x28, x28, %[exit_check_size]", f"b {done}b",
            f"{miss}:", f"str {self.h.retaddr}, [{self.h.getpc}]",
            *self.h.save, f"mov x0, {self.env}", f"blr {helper}",
            "mov x27, x0", *self.h.restore, "mov x28, x27", f"b {done}b"]

    def branch(self, arm):
        """ The harness's branch to the gadget's target if arm holds, or if
        Target made this gadget of one that branches, the jump each way. """
        if self.spec.jumps:
            hot, cold = self.h.jumps(arm, (*self._labels(), *self._labels()))
            self.emit(*hot)
            self.cold += cold
        else:
            self.emit(*self.h.branch(arm, self._labels()))


# The words of a gadget that uses Body.lookup_tb(): helper_lookup_tb_ptr(), where
# the log level is, the log bits that want to see each TB, and the code of the
# TB that it found the last time, which it writes itself.
LOOKUP_WORDS = ["helper", "loglevel", "log_mask", "code"]
LOOKUP_OPERANDS = {
    "cflags_ofs": "TCTI_LOOKUP_CFLAGS_OFS",
    "jc_ofs": "TCTI_LOOKUP_JC_OFS",
    "bp_ofs": "TCTI_LOOKUP_BP_OFS",
    "io_ofs": "TCTI_LOOKUP_IO_OFS",
    "jc_array": "TCG_LOOKUP_JC_ARRAY_OFS",
    "hash_shift": "TCTI_LK_HASH_SHIFT",
    "hash_page": "TCTI_LK_PAGE_MASK",
    "hash_addr": "TCTI_LK_ADDR_MASK",
    "tb_flags": "offsetof(TranslationBlock, flags)",
    "tb_cs_base": "offsetof(TranslationBlock, cs_base)",
    "tb_code": "offsetof(TranslationBlock, tc.ptr)",
    "icount_bit": "__builtin_ctz(CF_USE_ICOUNT)",
    "exit_check_size": "TCTI_EXIT_CHECK_SIZE",
}

# The "i" asm operands that Body and TctiHarness use, which the C compiler
# works out from QEMU's definitions. They are the TLB lookup's (see
# tcti_memory.tlb_operands()), with two changes: the CPUTLBDescFast's offset
# is a word instead, and the comparator is two operands, one to read and one
# to write, as a gadget may do both.
BODY_OPERANDS = {
    "tlb_shift": "TCTI_TLB_INDEX_SHIFT",
    "tlb_cmp_read": "offsetof(CPUTLBEntry, addr_read)",
    "tlb_cmp_write": "offsetof(CPUTLBEntry, addr_write)",
    "tlb_addend": "offsetof(CPUTLBEntry, addend)",
    "tlb_page_mask": "TCTI_TLB_PAGE_MASK",
    "exit_ofs": "TCTI_EXIT_REQUEST_OFS",
}


class Target:
    """ A target's gadgets. A generator subclasses this:

    gadgets()    every gadget, as Gadgets, but those that branches makes
    write(g)     writes the body of g.spec with g, a body_class
    file(spec)   the name of the C file the gadget goes to: rcg_gadgets_<it>.c
    tests        by name, functions that write the cases of a test to the file
                 they are given, usually with write_cases()

    generator is the script's name, for the files it writes. files are the
    names file() gives, which must be those in the target's meson.build: they
    compile in parallel. includes are the headers and operands the asm operands
    the bodies need besides BODY_OPERANDS, and assumptions what the bodies
    take for granted of QEMU's definitions: conditions which must be false.
    harness is TCTI's. word_names are the words' names besides MEMORY_WORDS,
    and narrow are those of them which always fit in 32 bits with their sign:
    env offsets and most immediates. table is the name of the file with the
    translator's table: two targets in one directory need different ones, and
    different files. """

    generator = "rcg-gen.py"
    table = "rcg-table.c.inc"
    files = ()
    includes = ("cpu.h",)
    operands = {}
    assumptions = ()
    body_class = Body
    word_names = ()
    narrow = ()
    tests = {}

    def __init__(self):
        self.harness = TctiHarness()
        self._names = None

    def gadgets(self):
        raise NotImplementedError

    def write(self, g):
        raise NotImplementedError

    def file(self, spec):
        raise NotImplementedError

    def all_gadgets(self):
        """ gadgets(), and after each that branches the one that also
        jumps. """
        for spec in self.gadgets():
            yield spec
            if spec.branches:
                jumps = copy.copy(spec)
                jumps.jumps = True
                yield jumps

    @staticmethod
    def full_name(spec):
        """ The gadget's name, with what Target adds. """
        return spec.name + ("_jumps" if spec.jumps else "")

    def body(self, spec, harness):
        """ spec's body, written in harness. """
        narrow = {*self.narrow, *MEMORY_WORDS}
        g = self.body_class(spec, harness, narrow)
        if isinstance(spec, Pair):
            g.begin("", spec.first, len(spec.second.stream(narrow)))
            self.write(g)
            g.begin(Pair.SECOND, spec.second, 0)
            self.write(g)
            g.begin("", spec, 0)
            self.write_pair(g, spec)
        else:
            self.write(g)
        return g

    def write_pair(self, g, pair):
        """ Improves on the body of a Pair, which is that of its first gadget
        and then that of its second. """

    def check_body(self, g):
        """ Checks a body beyond what check() does. """

    def check(self):
        """ Renders every gadget's body and checks that each names only the
        asm operands there are and the registers a body may use, none of V8
        to V15, which TCTI expects unchanged, that every branch it makes has
        a label to go to, and that slow paths keep what is needed after them.
        Returns how many gadgets there are. """
        h = CheckHarness()
        operands = {**BODY_OPERANDS, **self.operands}
        allowed = {*h.scratch, h.env, h.retaddr, "x15", "sp", "lr", "xzr"}
        assert not set(self.word_names) & set(MEMORY_WORDS)
        assert set(self.narrow) <= set(self.word_names)
        names = set()
        last = None
        for spec in self.all_gadgets():
            name = self.full_name(spec)
            assert name not in names, name
            names.add(name)
            assert len(set(spec.words)) == len(spec.words), name
            assert isinstance(spec, Pair) or \
                set(spec.words) <= {*self.word_names, *MEMORY_WORDS}, name
            assert not spec.branches or not spec.accesses_memory or \
                spec.first, name
            assert not spec.pure or not (spec.accesses_memory or
                                         spec.branches or spec.first), name
            if spec.ordered and not spec.first:
                assert spec.accesses_memory, name
                assert name == f"{last.name}_ord", name
                assert spec.words == last.words, name
            if not spec.jumps:
                last = spec
            g = self.body(spec, h)
            lines = g.lines()
            assert (g.table is not None) == spec.has_table, name
            g.check_reads()
            g.check_joins()
            self.check_body(g)
            labels = {line[:-1] for line in lines
                      if re.fullmatch(r"\d+:", line)}
            for line in lines:
                if line.startswith("//"):
                    continue
                for operand in re.findall(r"%\[(\w+)\]", line):
                    assert operand in operands, (spec.name, line)
                # The getpc register may appear, but only as a base address.
                regs = line.replace(f"[{h.getpc}]", "")
                for reg in re.findall(r"\b([xw](?:\d+|zr)|sp|lr)\b", regs):
                    assert "x" + reg[1:] in allowed or reg in allowed, \
                        (spec.name, line)
                for reg in re.findall(r"(?<![.%])\b[vqdsh](\d+)\b", line):
                    assert not 8 <= int(reg) <= 15, (spec.name, line)
                for target in re.findall(r"(?<!\.)\b(\d+)[bf]\b", line):
                    assert target in labels, (spec.name, line)
        return len(names)

    def write_gadgets(self, outdir):
        """ Writes the gadgets to outdir as naked functions, and the file
        table, which write_table() fills. """
        operands = ", ".join(f'[{k}] "i" ({v})' for k, v in
                             {**BODY_OPERANDS, **self.operands}.items())
        files = {}
        for name in self.files:
            f = open(os.path.join(outdir, f"rcg_gadgets_{name}.c"), "w")
            print(f"/* Automatically generated by {self.generator}. "
                  "Do not edit. */\n", file=f)
            for include in ("qemu/osdep.h", *self.includes,
                            "tcti-gadget-defs.h"):
                print(f'#include "{include}"', file=f)
            print("", file=f)
            files[name] = f

        count = instructions = 0
        for spec in self.all_gadgets():
            f = files[self.file(spec)]
            name = self.full_name(spec)
            lines = self.body(spec, self.harness).lines()
            count += 1
            instructions += sum(1 for line in lines
                                if not line.endswith(":") and
                                not line.startswith("."))
            print(f'void rcg_gadget_{name}(void) RCG_SYMBOL("{name}");',
                  file=f)
            print(f"__attribute__((naked)) void rcg_gadget_{name}(void)",
                  file=f)
            print("{\n    asm(", file=f)
            for line in lines:
                print(f'        "{line}\\n"', file=f)
            print(f"        :: {operands});\n}}\n", file=f)
        for f in files.values():
            f.close()

        with open(os.path.join(outdir, self.table), "w") as out:
            p = lambda *a: print(*a, file=out)
            p(f"/* Automatically generated by {self.generator}. "
              "Do not edit. */\n")
            if self.assumptions:
                p("/* What the bodies assume of QEMU's definitions. */")
            for assumption in self.assumptions:
                p(f"QEMU_BUILD_BUG_ON({assumption});")
            p(f"QEMU_BUILD_BUG_ON(RCG_MAX_WORDS != {len(WORD_REGS)});\n")
            p("/* What the gadgets that jump expect: RCGBranch.start. */")
            p("#define RCG_JUMPS_START " +
              self.harness.JUMPS_STARTS[self.harness.jumps_start] + "\n")
            p("/* The operand words, after those that every target has. */")
            p("enum {")
            for i, word in enumerate(self.word_names):
                bit = " | RCG_W_NARROW" if word in self.narrow else ""
                p(f"    RCG_W_{word.upper()} = "
                  f"{i + 1 + len(MEMORY_WORDS)}{bit},")
            p("};\n")
            for spec in self.all_gadgets():
                name = self.full_name(spec)
                p(f'void rcg_gadget_{name}(void) RCG_SYMBOL("{name}");')
            p("")
            self.write_table(out)

        sys.stderr.write(f"RCG: {count} gadgets with {instructions} "
                         f"instructions (~{instructions * 4 // 1024} KiB).\n")

    def write_table(self, out):
        """ Writes the translator's table: by default rcg_gadgets[], one
        RCGGadget for each of gadgets() but the Pairs, indexed by
        RCG_G_<its name>. """
        p = lambda *a: print(*a, file=out)
        specs = [spec for spec in self.gadgets() if not isinstance(spec, Pair)]
        p("enum {")
        for i, spec in enumerate(specs):
            if not spec.ordered:
                p(f"    RCG_G_{spec.name.upper()} = {i},")
        p("};\n")
        p("static const RCGGadget rcg_gadgets[] = {")
        for spec in specs:
            p(f"    {self.table_entry(spec)},")
        p("};")

    def write_pair_table(self, pairs, out, name="rcg_pairs"):
        """ Writes the array called name of pairs, for rcg_pairs_init(). """
        p = lambda *a: print(*a, file=out)
        p(f"static const RCGPair {name}[] = {{")
        for pair in pairs:
            p(f"    {{ rcg_gadget_{pair.first.name}, "
              f"rcg_gadget_{pair.second.name}, rcg_gadget_{pair.name} }},")
        p("};\n")

    def table_entry(self, spec):
        """ spec's RCGGadget. That of its ordered twin, if it has one, must
        come right after it in the array. """
        if self._names is None:
            self._names = {spec.name for spec in self.gadgets()}
        words = ", ".join(f"RCG_W_{word.upper()}" for word in spec.own_words)
        # What a joined gadget accesses is the business of its first.
        access = ([] if spec.first else
                  (["RCG_LOAD"] if spec.loads else []) +
                  (["RCG_STORE"] if spec.stores else []) +
                  (["RCG_PURE"] if spec.pure else []) +
                  (["RCG_HAS_ORDERED"] if f"{spec.name}_ord" in self._names
                   else []))
        jumps = f"rcg_gadget_{spec.name}_jumps" if spec.branches else "NULL"
        return (f"{{ rcg_gadget_{spec.name}, {jumps}, {{ {words or 0} }}, "
                f"{' | '.join(access) or 0} }}")

    def gadgets_taken(self, nm, trace):
        """ The names of the gadgets that trace says were picked, in order,
        with None for each instruction left to TCG: the output of QEMU with
        "-trace rcg_*", from the build that nm is nm's listing of. None if it
        does not fit the listing. """
        names = {}
        for line in open(nm):
            parts = line.split()
            m = re.fullmatch(r"\w*?rcg_gadget_(\w+)", parts[-1]) \
                if len(parts) == 3 else None
            if m:
                names[int(parts[0], 16)] = m[1]
        picked = []
        for line in open(trace):
            m = re.search(r"rcg_(?:insn pc 0x[0-9a-f]+|jumps) gadget "
                          r"(0x[0-9a-f]+)", line)
            if m:
                picked.append(int(m.group(1), 16))
            elif "rcg_insn_declined" in line:
                picked.append(None)
        seen = set(picked) - {None}
        if not seen:
            return []
        # The one ASLR slide, a whole number of 16 KiB pages, that puts every
        # gadget taken on a gadget.
        first = min(seen)
        slides = [s for s in (first - a for a in names) if s % 0x4000 == 0
                  and all(g - s in names for g in seen)]
        if len(slides) != 1:
            return None
        return [names[g - slides[0]] if g else None for g in picked]

    def check_coverage(self, order, nm, traces):
        """ Checks that the traces, from runs of the target's RCG tests, took
        every gadget that the translator or TCTI can pick under order:
        "ordered" where tcg_ldst_ordered() holds, which picks the ordered
        twins, else "plain". The events come at translation, so this says
        that each gadget was picked, not that it ran. Returns whether it is
        so. """
        taken, ok = set(), True
        for trace in traces:
            picked = self.gadgets_taken(nm, trace)
            if picked is None:
                print(f"{trace}: cannot place the gadgets taken",
                      file=sys.stderr)
                return False
            taken.update(picked)
            ok &= self.check_picked(picked)
        twins = any(spec.ordered for spec in self.gadgets())
        want = {self.full_name(spec) for spec in self.all_gadgets()
                if spec.ordered == (order == "ordered") or
                not spec.accesses_memory or not twins}
        for name in sorted(want - taken):
            print(f"never taken: rcg_gadget_{name}", file=sys.stderr)
        print(f"RCG: {len(want & taken)} of {len(want)} {order} gadgets "
              f"taken", file=sys.stderr)
        return ok and want <= taken

    def check_picked(self, picked):
        """ Checks the gadgets of one run beyond their number: whether
        neighbors that can be joined were, for example. """
        return True


def write_cases(cases, out, prefix, macros, entry, generator="rcg-gen.py"):
    """ Writes the cases of a test in C: for each, macros(case, name), lines
    that make its function called name from the instructions' text, then
    <prefix>cases[], an array of struct rcg_case with entry(case, name) for
    each. The names are prefix and a number. """
    cases = list(cases)
    print(f"/* Automatically generated by {generator}. Do not edit. */\n",
          file=out)
    for i, case in enumerate(cases):
        for line in macros(case, f"{prefix}{i}"):
            print(line, file=out)
    print(f"\nstatic const struct rcg_case {prefix}cases[] = {{", file=out)
    for i, case in enumerate(cases):
        print(f"    {{ {entry(case, f'{prefix}{i}')} }},", file=out)
    print("};", file=out)


def main(target, doc):
    """ A generator's command line. target is a Target or, for a generator
    that serves several, a dict of what makes each, by the name that --target
    takes. """
    parser = argparse.ArgumentParser(description=doc.strip().split("\n\n")[0])
    several = isinstance(target, dict)
    if several:
        parser.add_argument("--target", required=True, choices=target,
                            help="which target the rest is for")
    parser.add_argument("--check", action="store_true",
                        help="render every gadget's body and check it")
    parser.add_argument("--gadgets", metavar="DIR",
                        help="write the gadgets for TCTI and their table "
                             "to DIR")
    parser.add_argument("--tests", nargs=2, metavar=("NAME", "FILE"),
                        help="write the cases of a test to FILE" +
                             ("" if several else
                              ": " + ", ".join(target.tests)))
    parser.add_argument("--coverage", nargs="+", metavar="ARG",
                        help="ORDER NM TRACE...: check that the traces "
                             "took every gadget for ORDER (ordered or "
                             "plain)")
    args = parser.parse_args()
    if several:
        target = target[args.target]()
    if not (args.check or args.gadgets or args.tests or args.coverage):
        parser.error("nothing to do")
    if args.tests and args.tests[0] not in target.tests:
        parser.error(f"there is no test {args.tests[0]}")
    if args.coverage and (len(args.coverage) < 3 or
                          args.coverage[0] not in ("ordered", "plain")):
        parser.error("--coverage takes ordered|plain NM TRACE...")

    if args.check:
        target.check()
    if args.gadgets:
        target.write_gadgets(args.gadgets)
    if args.tests:
        with open(args.tests[1], "w") as out:
            target.tests[args.tests[0]](out)
    if args.coverage:
        order, nm, *traces = args.coverage
        if not target.check_coverage(order, nm, traces):
            sys.exit(1)
