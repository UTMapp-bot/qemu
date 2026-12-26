.. SPDX-License-Identifier: GPL-2.0-or-later

.. _tcg-rcg:

=============================================
RCG: one gadget for a whole guest instruction
=============================================

TCTI (``tcg/aarch64-tcti``) runs translated code as a stream of addresses of
gadgets, one or a few AArch64 instructions each, that were compiled into QEMU.
Every TCG op is at least one gadget, and every gadget costs a dispatch, so what
matters for speed is how many there are. RCG, the "rich code generator", gives
a guest instruction one gadget that does all of it: load the operands from
``env``, compute, access guest memory, write the results and the flags.

RCG is not another translator. QEMU's decoder and all its checks run first, and
the target's code then asks whether there is a gadget. If there is none, for a
rare instruction, an unusual CPU mode or an operand that is awkward, TCG's ops
are emitted as always, in the same TB. State is in ``env`` in the form that TCG
keeps it in, so the two can alternate.

``-accel tcg,rcg=off`` turns the gadgets off, which is how the tests compare
them with TCG.

The parts
=========

``tcg/aarch64-tcti/rcg.py``
  What the generators of all targets share. ``Gadget`` describes a gadget,
  ``Body`` writes one, with the accesses to guest memory and ``env``, and
  ``Target`` writes them all with their table, and checks them. Its docstrings
  are the reference.

``target/ARCH/tcg/rcg-gen.py``
  The target's generator: tables of what gadgets there are, and what each does.
  Meson runs it. Nothing that it writes is checked in.

``include/tcg/rcg-insn.h``
  For the translator: ``RCGInsn``, which describes the instruction to put a
  gadget in place of, and ``rcg_gen()``, which emits it.

``target/ARCH/tcg/rcg.c.inc``
  The target's half: from the decoded instruction to an ``RCGInsn``.

``tcg_gen_rich()`` and its kin (``include/tcg/tcg-op-common.h``)
  The TCG ops below that, ``rich`` and ``rich_br`` (see :ref:`tcg-ops-ref`).

``tests/tcg/ARCH/system/rcg-*``
  Tests whose cases come from the generator's tables.

x86 is the first target and the most complex one, as its instructions combine
operations, operand forms, sizes and addresses. A RISC needs much less: see
`Adding a target`_. AArch64 is one whose instructions are those of the host. Its
gadgets for Advanced SIMD and floating point, which are most of them, are found
by the encoding of the guest's instruction, and are hooked in at one place, the
check that every such instruction makes last before it emits code. PowerPC, in
``target/ppc/rcg-gen.py`` and ``target/ppc/translate/rcg.c.inc``, is another,
with 32-bit and 64-bit CPUs, both byte orders, floating point and vectors.

A gadget
========

This is ``addi`` for a 64-bit RISC, from the stream of a TB::

    &rcg_gadget_addi, env offset of rd, env offset of rs1, the immediate

The gadget loads these three *operand words* from the stream first, so one
gadget serves all registers and immediates. It then loads ``rs1``, adds, stores
``rd`` and jumps to the next gadget in the stream.

The registers a body may use are in ``rcg.Harness.scratch``, with ``x0`` to
``x4`` (``ADDR``, ``A``, ``B``, ``R`` and ``T``) for values and ``x5`` to
``x12`` for the words. The vector registers V8 to V15 must stay as they are.

A gadget that accesses guest memory has two more words, the ``MemOpIdx``
(``oi``) and where the TLB of its MMU index is (``tlb``). For those, two words
that fit in 32 bits share one word of the stream: name the words for which that
always holds in ``narrow``. ``env`` offsets do, and displacements often.

Adding a target
===============

1. The generator
----------------

.. code-block:: python

  import rcg
  from rcg import A, ADDR, B, R

  class RISC(rcg.Target):
      files = ("int", "mem")          # rcg_gadgets_int.c, rcg_gadgets_mem.c
      word_names = ("d", "s1", "s2", "imm")
      narrow = word_names

      def gadgets(self):
          yield rcg.Gadget("addi", ["d", "s1", "imm"])
          yield rcg.Gadget("lw", ["d", "s1", "imm", "oi", "tlb"], loads=True)
          yield rcg.Gadget("beq", ["s1", "s2"], branches=True)

      def file(self, spec):
          return "mem" if spec.accesses_memory else "int"

      def write(self, g):
          if g.spec.name == "addi":
              g.read_env(A, "s1")
              g.emit(f"add {R}, {A}, {g.word('imm')}")
              g.write_env(R, "d")
          elif g.spec.name == "lw":
              g.read_env(ADDR, "s1")
              g.emit(f"add {ADDR}, {ADDR}, {g.word('imm')}")
              g.load(A, ADDR, 32, signed=True)
              g.write_env(A, "d")
          elif g.spec.name == "beq":
              g.read_env(A, "s1")
              g.read_env(B, "s2")
              g.emit(f"cmp {A}, {B}")
              g.branch("eq")

  if __name__ == "__main__":
      rcg.main(RISC(), __doc__)

Write tables and loops over them rather than one function per instruction, and
take sizes and signs from the table. Set these as well where they apply:

- ``body_class``: a subclass of ``Body`` with what the target's bodies have in
  common, such as reading a register or setting the flags. Its
  ``helper_prefix`` is what ``HELPER()`` puts before a helper's name
  (``target_ARCH_``), for ``call_helper()``.
- ``operands``: offsets in ``env`` and other constants that the C compiler has
  to fill in, which bodies use as ``%[name]``; ``assumptions``: what must be
  false of QEMU's definitions, for example that two fields are not adjacent.
- ``self.harness = rcg.TctiHarness("addi32_env_goto_tb")`` in ``__init__()``:
  how the TBs of the target jump, see `5. Branches`_.

Registers of 32 bits (``target_ulong`` or ``TCGv_i32`` globals) are four bytes
in ``env``: ``read_env()`` and ``write_env()`` take the size.

In ``meson.build``, let the generator write its files, which ``files`` in the
generator must match::

  if get_option('tcg_threaded_interpreter')
    arch_ss.add(when: 'TARGET_ARCH64', if_true: custom_target('rcg-gadgets-arch',
      output: ['rcg-table.c.inc', 'rcg_gadgets_int.c', 'rcg_gadgets_mem.c'],
      input: files('rcg-gen.py'),
      depend_files: rcg_modules,
      command: [python, '@INPUT@', '--gadgets', '@OUTDIR@']))
  endif

One generator can serve several targets, such as a 32-bit and a 64-bit one:
give ``rcg.main()`` a dict of the ``Target`` classes, choose with ``--target``,
and let each name its own ``files`` and ``table``.

2. The translator
-----------------

.. code-block:: c

  #ifdef TCG_HAVE_RCG
  #include "tcg/rcg-insn.h"
  #include "tcg/rcg-table.c.inc"

  static void rcg_src(RCGInsn *r, unsigned word, int reg)
  {
      if (reg) {
          rcg_word_in(r, word, tcgv_tl_temp(cpu_gpr[reg]));
      } else {
          rcg_word(r, word, RCG_ZERO_OFS);
      }
  }

  static bool rcg_rri(DisasContext *ctx, int gadget, int rd, int rs1,
                      int64_t imm)
  {
      RCGInsn r = { };

      if (!rcg_usable(ctx->base.plugin_enabled) || !rd) {
          return false;
      }
      rcg_word_out(&r, RCG_W_D, tcgv_tl_temp(cpu_gpr[rd]));
      rcg_src(&r, RCG_W_S1, rs1);
      rcg_word(&r, RCG_W_IMM, imm);
      rcg_gen(&rcg_gadgets[gadget], &r, ctx->base.pc_next);
      return true;
  }
  #endif

The hook is in the function that would emit the TCG ops for the instruction:
``trans_*()`` for a decoder made by decodetree, or the target's own. It must
come after everything that function checks, and after everything it emits that
the gadget does not do::

  static bool trans_addi(DisasContext *ctx, arg_addi *a)
  {
      return rcg_rri(ctx, RCG_G_ADDI, a->rd, a->rs1, a->imm) ||
             gen_arith_imm(ctx, a, tcg_gen_addi_tl);
  }

Decide whether there is a gadget before emitting anything: ``rcg_gen()`` may
start with a barrier.

What matters most is to say correctly which globals the gadget reads
(``rcg_in()``, ``rcg_word_in()``) and writes (``rcg_out()``,
``rcg_word_out()``). TCG keeps globals in host registers, and stores or reloads
only those that are named. State that has no global, such as most vector
registers, is always in ``env`` and is not named. A gadget that writes only a
part of a global, or not always, also reads it. If it writes a fixed register
whose offset is not a word, name that too.

Do not search a list of instructions for each one translated:
let the hooks name the gadget.

A register that always reads as zero is at ``RCG_ZERO_OFS``, and one that
ignores writes is at ``RCG_SINK_OFS``.

3. Guest memory
---------------

``Body.load()`` and ``Body.store()`` look the address up in the TLB as TCTI's
own gadgets do, and call the same helper of ``cputlb`` on a miss or anything
else that is special, such as I/O, watchpoints and pages with code. That call
changes registers, so what the body still needs after it must be known to
``Body``: ``read_env()`` and ``load()`` take care of theirs, and
``g.define(reg)`` is for a value that ``emit()`` made, such as an address that
is written back to its register. ``--check`` finds where that is missing.

- ``signed`` extends a value with its sign, and ``bswap`` is for a guest whose
  endianness is not the host's; the ``MemOp`` in the ``MemOpIdx`` says so as
  well. For a guest that can change its endianness there are two gadgets.
- Ask ``tcg_rich_access()`` before emitting a gadget. It says whether one can
  make an access with this ``MemOp``, and whether it must not let a misaligned
  address through. For that, write the gadget with ``align=True``.
- For 32-bit guest addresses, compute the address in a ``w`` register, so that
  the upper half is zero.
- An atomic instruction is TCG's, as is one with acquire or release semantics
  unless its barriers are emitted around the gadget.

**Faults.** A helper finds the guest's state at a fault from the return address,
which is in the stream after the gadget's words, so it is always that of the
gadget's instruction. The gadget must not have written anything by then that
TCG's ops would not have written: *load, store, then write registers and
flags*. An instruction with two stores, or a load and a store (a
read-modify-write), can fault at the second; what it did before must be
harmless when it is started again. Everything that can go wrong must be done
in the gadget or before it, and nothing between the gadget and the end of the
instruction may depend on it having faulted.

**Order.** ``rcg_gen()`` emits the barriers that TCG would. A guest with a strong
order that acquire and release instructions can give (x86) has a second gadget
for each that accesses memory, with ``ordered=True`` and the same name and
``_ord``, right after the first in ``gadgets()``. ``Body`` then writes ``LDAPR`` and ``STLR``, and ``rcg_gen()``
picks it if the host has them. Guests whose ``guest_default_memory_order`` is 0
need none, nor do those with ``TCG_MO_ALL``, whose gadgets may instead have the
``DMB ISH`` before each access inside and be emitted with ``rcg_gen_ordered()``
(m68k). A gadget with more than one access
has to order them itself, as TCG's barrier between them would. The exceptions
are parts of one large access: the halves of a vector, and the registers of
m68k's ``MOVEM``.

4. Flags and condition registers
--------------------------------

Keep the state exactly as TCG's code for the instruction leaves it, lazy flags
included, as the next instruction may be TCG's. The gadget computes them with
AArch64's flag-setting instructions where those match. Where a condition is
read, the generator has a gadget for each state it can be read from, and the
translator knows which that is from the instruction before in the TB (x86's
``cc_op``).

TCG drops ops whose results nobody reads, but not a gadget. So do not have one
compute flags that are expensive and usually overwritten: give those a gadget
of their own after it, with ``pure=True``, which says that it does nothing but
write the globals that are named and can be dropped as well. The flags of
x86's rotates are done like this.

5. Branches
-----------

A gadget with ``branches=True`` ends with ``g.branch(arm)``, which goes to a
label if the AArch64 condition ``arm`` holds. ``rcg_gen_br()`` emits it in place
of ``brcond``. The translator then emits the jumps for each way as always.

Nearly always, each way is a ``goto_tb``. ``Target`` makes a second gadget with
the same body that does those jumps too, and TCTI uses it if both ways start
with the gadget that it was made for. Which that is depends on how the target's
translator sets the pc for a jump, so tell ``TctiHarness()``. The translator
passes ``RCG_JUMPS_START``, which the generator writes, to ``rcg_gen_br()``.

========================  =====================================================
``TctiHarness()``         The code of each way
========================  =====================================================
``addi_env_goto_tb``      adds to a 64-bit pc, then ``goto_tb`` (``CF_PCREL``)
``addi32_env_goto_tb``    the same with a 32-bit pc
``goto_tb``               ``goto_tb``, and sets the pc only after it, for the
                          case that the jump is not linked
========================  =====================================================

An indirect jump sets the pc and then looks for the next TB, with
``tcg_gen_lookup_and_goto_ptr()``. TCTI does the lookup in a gadget if the
target describes its state in ``tcg_lookup_key``
(``include/tcg/lookup-key.h``). A target whose ``cs_base`` is always 0 can have
faster ones, which know where its state is and also set the pc: write them with
``Body.lookup_tb()``, and name them in ``tcg_lookup_key.own`` with the gadget
that sets the pc and that each takes the place of. If the translator knows all
of the state at the jump but the pc, which it does where it could use
``goto_tb``, no state in ``env`` is needed: ``lookup_tb()`` also takes flags and
``cs_base`` from words of the gadget. The translator emits such a gadget with
``raises`` set, as it leaves the TB, and an ``exit_tb`` after it.

``-trace 'rcg_*'`` shows as ``rcg_jumps`` where it was used. If it never is, look
at ``-d op`` and ``-d out_asm`` for what is between the branch and the jump.

6. Joining neighbors
--------------------

Two instructions that often follow each other can share a gadget: a comparison
and the branch on it above all, which then does not need to go through the
flags in memory. ``rcg_prev_op()`` finds the gadget emitted for the instruction
before. ``rcg_gen_br_join()`` and ``rcg_gen_join()`` replace it by one for both,
which belongs to the first instruction, so the second must not be able to fault.
The gadget still leaves the state that both instructions do.

In the generator, ``first`` is the ``Gadget`` of the first instruction, whose
words the joined one starts with, and the names of the second's must be
different from those::

  rcg.Gadget("slt_bnez", [*slt.words, "zero"], first=slt, branches=True)

Any two gadgets, of which the second may fault too, can run as one ``rcg.Pair``,
whose body is that of the first and then that of the second. ``rcg_pairs_init()``
takes the table that ``Target.write_pair_table()`` writes of them, and
``rcg_gen_pair()``, called instead of ``rcg_gen_ordered()``, uses one where the
two are neighbors. That saves the jump from one to the other. ``write_pair()``
can improve on the body: x86's makes one access of two PUSHes or POPs.

Generate a pair only if a measurement shows that it is worth its size: count
pairs in a trace of real guests, and compare the speed with it and without.
Fusing everything that can follow each other gains little over one gadget per
instruction, and costs far more code.

7. Tests
--------

RCG must give what TCG gives. The generator writes the cases of the tests
(``Target.tests``, ``rcg.write_cases()``) from the tables that it makes the
gadgets from:

- ``rcg-insns``: every form of every instruction, and its neighbors which have no
  gadget, over the values in ``tests/tcg/multiarch/system/rcg-common.h``. All
  registers, the flags and the memory around the operand are hashed, and
  ``tests/tcg/scripts/rcg-diff.sh`` compares the hashes with those of
  ``rcg=off``. ``rcg-random`` is the same with random values.
- ``rcg-faults``: every memory form at each byte across the end of a page, with
  the second page absent and read-only. At the fault, the state must be that
  before the instruction, and after mapping the page the result that without
  the fault.
- Both again with ``-accel tcg,tcti-ordered=off`` if the target has ordered
  gadgets, and branches with ``-d nochain`` as well, as linked TBs use the
  other gadget.

They run in the target's system mode test environment. Those of x86-64 are an
example of how to set up registers, map pages and catch exceptions.

Where instructions have few forms and a regular encoding, a test can go through
all encodings instead, and needs no cases from the generator: those of AArch64
do so. They also have ``rcg-programs``, which runs random programs, where
gadgets and TCG's ops take each other's results.

The hashes of ``rcg=off`` under TCTI should in turn be those of a build with the
JIT. Compare these once by hand, as helpers can differ between the two builds.

A test that passes does not show that a gadget was used at all. Always check
the coverage too, for the build and the traces of the tests::

  nm libqemu-ARCH-softmmu.dylib > nm.txt
  qemu-system-ARCH ... -trace 'rcg_*' -D trace1.txt
  target/ARCH/tcg/rcg-gen.py --coverage plain nm.txt trace1.txt trace2.txt

A generator that serves several targets needs ``--target`` as well.

It lists the gadgets that were never taken. A gadget that no test can take is
one that the translator does not pick, a bug in one or the other.
``rcg_insn_declined`` in a trace of a real guest shows what is left to TCG; count
those to see what to add next.
