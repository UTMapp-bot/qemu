.. SPDX-License-Identifier: GPL-2.0-or-later

.. _hvdbt:

==========================================
x86-64 guests in a Hypervisor.framework VM
==========================================

``-accel tcg,hybrid=on`` on an Apple silicon Mac runs the 64-bit code of an
x86-64 guest in a virtual machine of the host.  The code is translated to
AArch64 and runs at EL0 of that machine.  A small *monitor* at EL1 keeps the
page tables which it runs with, and delivers x86 exceptions.  TCG does
everything else: firmware, boot loader, real mode, 32-bit kernels, and single
instructions which the engine does not have.

This document describes who may access what, and what keeps several vCPUs from
getting in each other's way.  The code is in ``target/i386/tcg/hvdbt``, and
``target/i386/tcg/system/hvdbt.c`` connects it with QEMU.

Parts
=====

===============  ===================  ==========================================
Part             Runs                 Job
===============  ===================  ==========================================
Translator       QEMU, any vCPU       x86 bytes in, AArch64 code out
                 thread, one at once
Host side        QEMU                 The VM, the code cache, calls of the
                                      monitor
Monitor          EL1                  Shadow page tables, exceptions, system
                                      instructions
Translated code  EL0                  The guest
Runtime          EL0                  Functions for long instructions, which
                                      blocks call
===============  ===================  ==========================================

A vCPU moves to the engine with the first code in the upper half of the address
space, which is the kernel of a 64-bit guest.  It comes back to TCG for a single
instruction (``SVC_FALLBACK`` and ``fall_back()``), or when QEMU has work for
it.  ``CPUX86State`` is only up to date while the vCPU is outside.
``cpu_synchronize_state()`` makes it leave.

What a processor keeps from a load is handed over as it was loaded: for segment
registers base, limit and flags, not only the selector.  The same selector can
be another descriptor in the next process.

A vCPU enters the engine with ``cpu_exec_start()``, and looks once more after
that whether it still may: exclusive work that was done just before, as for the
start of a dirty log, did not wait for it.

Protection
==========

The rules below do not rely on what translated code does.  The assumption is
that a program in the guest can make EL0 execute *any* AArch64 instruction, with
any register values.  It is then still held by its page tables and by what the
monitor accepts.

Most instructions that are not for EL0 are exceptions to the monitor, which
makes a #UD of them.  Some end the run of the vCPU instead, and which ones
depends on the host and on macOS.  So there is no list: whatever ends the run
while the vCPU is at EL0, and is not one of the few accesses to memory that the
host knows, goes to the monitor as an undefined instruction
(``el0_undefined()``).  The program in the guest gets the exception.  Only what
the monitor itself does can stop the VM, and that is a bug of the engine.

What a program can reach
------------------------

Each vCPU has *spaces*: one pair of page table roots (TTBR0, TTBR1) for each
address space of the guest **and** privilege level.  A user space only has pages
which the guest's page tables allow CPL 3 to access.  A page of the guest's
kernel is not in there with less permissions, it is not in there.  No page of
the guest is executable for AArch64.

Besides guest memory EL0 has this:

=====================  ==========  =============================================
Memory                 At EL0      Exists in
=====================  ==========  =============================================
Translated code        execute     all spaces.  It can not be read, and is
                                   neither secret nor privileged: it does what
                                   the space allows
Constants              read        all spaces
Clock parameters       read        all spaces of this vCPU
x87 and AVX registers  read/write  all spaces of this vCPU.  These are registers
                                   of x86, which the guest's kernel saves and
                                   restores
Lookup table           read        this space, on this vCPU.  Kernel spaces that
                                   share the kernel's page tables also share
                                   this
Return stack, scratch  read/write  the same
Kernel page            read/write  kernel spaces of this vCPU.  RFLAGS.IF, CR8,
                                   the other GS base, copies of control
                                   registers, hints to call the monitor
=====================  ==========  =============================================

So a program can change its own registers and mispredict its own returns.  A
return stack entry which is wrong makes this program run another piece of
translated code, in its own space.  Kernel spaces have their own.

Everything else is for EL1 only: the x86 system state (CPL, control registers,
MSRs, descriptor tables, segments), the shadow page tables, the maps of guest
memory.  The registers of EL0 are data for the monitor.  It has its own stack
and per-vCPU pointer, checks the privilege level of each request itself, and
finds the x86 instruction from the address of the request.

On the way from CPL 0 to CPL 3 the monitor clears the registers which translated
code uses as scratch, also if TCG has done the return and the vCPU comes back at
CPL 3.  For a program the scratch memory and the return stack are empty after a
switch to another address space.

Addresses
---------

x86 has 48-bit addresses and calls an address canonical when bits 63 to 47 are
equal.  The engine's memory is at addresses which are not canonical.  An access
to an address which is not canonical faults in the MMU, because nothing is
mapped there or because it is for EL1, and the monitor raises #GP, or #SS for
the stack segment.

There is one exception.  An access to the few pages of the table above which EL0
can read or write, at ``HVDBT_WINDOW``, does not fault although the architecture
asks for #GP.  The program finds its own state there and nobody else's.  AArch64
has no way to tell a load of the translator from a load of the guest at the same
privilege level, and a check in front of each access would be a rule which
depends on translated code.

The host
--------

The VM has guest RAM and video memory (no execute permission), and the engine's
own memory.  Of that, only the monitor's data is writable for the VM: the text
of the monitor, translated code, the tables which describe it, constants and the
page tables of the monitor itself are read-only in stage 2.

QEMU keeps its own copy of all it needs to rely on.  It never reads back a block
table, an index or a length from memory which the VM can write.  Arguments of a
call from the monitor are copied once and checked; addresses must be in RAM.  Of
control registers and RFLAGS only the bits which the engine has are taken over.

QEMU can always stop a vCPU.  If one is asked to stop, and then runs for 5
seconds without a call to the host, or is interrupted for 60 seconds and makes
none, the engine gives up and the VM stops with an internal error.  Time in
which the Mac sleeps or QEMU is stopped does not count.

Shadow page tables
==================

The shadow page tables are a TLB, and follow the rules which x86 has for its
TLB: an entry may be kept until the guest invalidates it, and must be gone after
that.  The page tables of the guest are ordinary memory.  Nobody watches writes
to them.

They are private to the vCPU, as a TLB is.  When a guest changes a mapping which
other vCPUs may use it sends them an interrupt, and each vCPU invalidates its
own.  There are no locks for this and there is nothing to race with: a vCPU only
changes its own tables, with the one exception below.

=========================  =====================================================
Guest does                 The monitor does
=========================  =====================================================
Access faults              Walks the guest's tables, sets A and D, adds an entry
                           and those of its neighbours that need no change of
                           the guest's tables
#PF is raised              Removes the entry for the address, as INVLPG does, in
                           the current address space
INVLPG, INVPCID 0          Removes the entry, or all of a large page, and
                           invalidates the TLB.  In the spaces of the PCID, and
                           for global pages in all
CR3 write, INVPCID 1 or 3  Marks the spaces of the PCID as flushed, except for a
                           CR3 write with bit 63.  There is no more than one
                           PCID if CR4.PCIDE is clear
CR0.WP, CR4, EFER change   Empties all spaces
=========================  =====================================================

To fill the tables again after each CR3 write would be slow for guests without
PCID.  A leaf table is a copy of one page table of the guest, or stands for 2 MB
of a large page.  It is known by the address of that table and the rights from
the levels above it (``leaf_key()``).  If the guest uses PCIDs CR3 is a part of
the name, too: a page of memory can stop to be a page table of one address space
and become one of another without a flush for either.  When a space that was
flushed is used again the monitor walks the upper levels of the guest's tables
for each of its leaf tables.  If they lead to the same ones it compares the
entries with what the guest's page tables have now, removes those that differ,
and keeps the rest and the ASID.  Otherwise it empties the space.

Entries for pages with the global bit are in one tree for all kernel spaces of
the vCPU.  Pages without it can be in there, too.  After a CR3 write they are
compared with the new page tables if they are few, and removed otherwise.  A
kernel that has more than a few of these does not share anything between address
spaces (page table isolation), and then each kernel space has its own tree.

A leaf table that is taken out of a tree is checked before it is used again.

A space gets a new ASID when it is emptied.  ASIDs are not shared between vCPUs,
since the host may run two of them on one core one after the other.

The order of steps when the space changes makes sure that no walk can enter a
kernel page in the TLB with the ASID of a user space: TTBR1 has an empty table
whenever TTBR0, which has the ASID, changes.

Memory and time
---------------

A leaf table stays when its space is emptied, since most are needed again soon.
Nobody tells the monitor that a process has ended.  So each vCPU has a number of
leaf tables that is enough for all memory twice (``LEAF_ENOUGH()``).  When it
has that many it goes round, and uses the memory of one which is in no tree and
was not used since it came by the last time.  If a guest really uses more it can
have twice the number, and then all tables are dropped.  With the lists below a
leaf table takes 6 to 8 KB, which is 38 to 50 MB for each vCPU if the last
address of memory is below 4 GB.  With a q35 machine and 4 GB of memory it is at
6 GB, and these are 50 to 67 MB.  A guest that has pages all over its address
space can get to twice that.  Nothing is given back to the host before QEMU
ends.

The monitor runs with interrupts masked, so what it does has to be short.  No
operation depends on how long the guest runs, or on how often a page is mapped:
the entries that allow writes to a frame are a doubly linked list, and work on
all of them is done in parts, with a look for interrupts in between.

Translated code
===============

A block is a sequence of x86 instructions within one page.  It is known by the
*physical* address of its first byte and the mode (CPL, code size and some
control bits).  It does not depend on the virtual address: a register has the
page that it runs at.  All vCPUs and all address spaces use the same blocks.  A
block is only entered at its first word.

A block branches directly only to blocks in the same page.  Everything else goes
through the lookup table of the space, which is indexed with the virtual
address, or for RET through the return stack.  The monitor adds an entry after
it has walked the guest's page tables for execute permission.  This table is to
the shadow page tables what the instruction TLB is to the data TLB, and follows
the same rules.

For each lookup table the monitor has a list of the pages that its entries, and
those of the return stack, were made from: address, frame, whether the page is
global, and the large pages that any of them are part of.  The rule:

* An entry may be added after a walk that has set A in all levels, for each page
  that the instructions are in.  The walk adds the page to the list.  If the
  list has the address with another frame or another G the table is emptied
  first.
* If the guest invalidates something, entries may stay if none of the pages on
  the list can be meant, or if all that can be are looked up again and are the
  same: present, with A, the frame, the rights and G.
* The pages that can be meant are: for one address, the page there, and all of a
  large page that the address is in; for a flush without global pages, those
  that are not global; for any other flush, all.
* A page that was looked up again counts from then on as what it is now.  If it
  has become a part of a large page, that is on the list, too: the next INVLPG
  may be for any address in it.
* What is not certain empties the table.
* A table that is emptied has no page on the list any more, not even the one
  that EL0 is in.  So whatever empties the current table, or replaces it, ends
  at the boundary of an instruction: EL0 goes on through ``code_goto()``, which
  puts the page on the list again.

==========================  ====================================================
Place                       What it does to lookup tables
==========================  ====================================================
INVLPG, INVPCID 0           ``map_flush_page()``, in both spaces of each address
                            space that can have the page.  For another PCID as
                            INVPCID 1
#PF                         The same, in the current address space
CR3 write, INVPCID 1 and 3  ``CHECK_LOCAL`` for the spaces that are flushed, and
                            the one that kernel spaces share
CR0.WP, CR4, EFER           ``CHECK_ALL``
INVPCID 2, flush by TCG     ``CHECK_ALL``
Space for another CR3       Emptied
Kernel shared no more       Emptied.  This waits for a CR3 write
Reset of the code cache     Emptied (``CHECK_EMPTY``)
Change of the mode bits     Emptied (``CHECK_EMPTY``)
Shadow tables dropped       Nothing: the guest has not invalidated anything
New ASID                    Nothing
==========================  ====================================================

A table is checked when its space is used again, or at once if it is the current
one (``map_check()``).

A direct branch between blocks needs none of this.  Both are in the same frame
and for the same mode, and who executes the first has got to it through an entry
for the page, or came from another block in it.

An instruction which crosses a page boundary is a block of its own that no other
block branches to directly.

Branches to a block that does not exist yet are requests to the monitor.  They
are on a list for the page, and become branches when the block is made.

Writes to code
--------------

x86 needs no cache maintenance after code is written.  Each frame of guest RAM
has a *frame word* in the monitor's memory:

* ``CODE``: there may be translated code of this frame.  No shadow entry of any
  vCPU allows writes to it.
* the list of all shadow entries that allow writes to it, linked in both
  directions.
* ``PINS``: vCPUs that have a translation of this frame in progress.
* ``GEN``: counts translations.
* a lock for all of this.

This is the only place where vCPUs touch each other's tables, and the lock is
never held across a call to the host.  The invariants:

1. A shadow entry that allows writes is on the list of its frame.
2. Adding an entry to the list, removing it and changing it from writable to
   read-only happen under the lock.  A bit in the entry says that it is on the
   list, and the vCPU that it belongs to does not touch it without the lock
   before that is clear.
3. If ``CODE`` is set nothing is added to the list.
4. The translator reads a frame only while it is pinned.  A pinned frame has
   ``CODE``, its list is empty, and the TLB invalidation for the entries that
   were on it is complete.
5. ``CODE`` is cleared only if there are no pins, and the host has dropped all
   blocks of the frame since the last translation.

To translate, a vCPU takes the lock, sets ``CODE``, makes all writable entries
read-only and takes them off the list, waits for the TLB invalidation, adds a
pin and drops the lock.  It calls the host, and then removes the pin and
increments ``GEN``.  If there are many entries it does a part of them, drops the
lock without a pin, and begins again after a look for interrupts.  Those that
are done are off the list, so it gets to the end.

A write to such a frame faults.  The vCPU remembers ``GEN``, calls the host to
drop the blocks, and takes the lock.  If there is no pin and ``GEN`` is the same
it clears ``CODE`` and adds a writable entry.  If not, or if the same
instruction faults again at the same address, TCG does the write.  So each vCPU
makes progress, even if another one executes the page all the time.

There are pages with code and data that is written often.  When all blocks of a
frame had to be dropped 16 times the host does not do it any more, until some
time has passed: each second allows it once more.  TCG does the
writes then, and only blocks that depend on the bytes which it writes are
dropped.  TCG also does the writes of a block to itself, so that what follows
the write is the new code.

Writes that do not go through a shadow page table (devices, TCG, and the monitor
when it pushes an exception frame) come first, then a full barrier, then the
question whether the frame has code.  The translator marks the frame first, then
has a full barrier, then reads.  One of the two sees the other.  TCG reports a
write before it does it, and once more after that: at once, or for writes of a
helper through a host address at the end of the TB.

Dropped blocks
--------------

The first instruction of each block is a NOP.  To drop a block the host replaces
it with an SVC, a change that Arm allows while others execute it, and marks the
entry in the table of all blocks as dead.  A vCPU inside the block finishes it,
as an x86 processor may finish instructions it has prefetched.  Branches to the
block become requests to the monitor again, which wait for a new block.  So a
branch always leads to a block that is current, however often the code changes.
Only lookup tables and return stacks can have the address of a dropped block,
and the monitor replaces an entry that led there.

Memory of the code cache is not used again before the cache is reset, and an
entry of the table of blocks only for the same instructions.  For that the host
brings all vCPUs to an instruction boundary, outside the VM or in a call that
allows it, and each vCPU empties the lookup table and the return stack of its
space before it goes on.  Those of its other spaces are marked, and
``mmu_activate()``, which is the only way to them, empties them.  An address in
the code cache is therefore good until the vCPU makes such a call.

Memory of the code cache is zero until a block is written.  A core which has
fetched an instruction before it was written gets an undefined instruction
exception, and the monitor tries again after an ISB.

Precise state
=============

All registers of x86 have their place in registers of AArch64 or in memory at
every instruction boundary.  An instruction changes no register before its last
access that can fault.  So for a fault the monitor only needs the address of the
x86 instruction, which it finds in a table of the translator.  REP MOVS and REP
STOS do 32 bytes at a time, and go on with single elements if that faults.

The arithmetic flags are left out where the next instructions write all of them
before one that reads them, or that can fault.  An interrupt handler can see old
values then, which nobody uses.

An interrupt of the host is taken where it happens.  If that is not a boundary
the monitor single-steps to the next one.  The request stays pending until the
monitor has asked what it is for.  Loops in a single instruction have a boundary
in them.

Floating point
==============

SSE and AVX instructions use the FPU of the host, with MXCSR in FPCR and FPSR.
The results are those of x86.  Where an operation of AArch64 gives something
else it is made to trap, and the monitor has TCG do the instruction:

* An invalid operation.  The NaN that x86 makes has another sign.
* With MXCSR.FTZ and without MXCSR.DAZ, operands that are denormal.

Hosts with FEAT_AFP have FPCR bits for these cases, and nothing has to trap.
Without it MXCSR.DAZ alone, and a denormal operand exception that is not masked,
are not possible.  A program that sets MXCSR like that runs on TCG.

An exception that is not masked in MXCSR traps, too, and becomes a #XM.

x87 instructions are done with integers, with the precision of 80 bits.

Memory ordering
===============

The vCPUs run with the total store order mode of the host (bit 1 of
``ACTLR_EL1``).  Atomic instructions are those of AArch64.

Where it is not as a processor
==============================

* The window described above, instead of a #GP.
* A page fault that TCG raises, for an instruction that it runs, does not
  invalidate the entry for its address.  Neither does plain TCG.  An entry stays
  until the next INVLPG or flush, which an operating system needs anyway to take
  away a page that was accessed.
* SMAP and UMIP are not offered to the guest, see below, so it has less
  protection against its own mistakes than on such a processor.
* A flush of the TLB also removes global pages of address spaces that do not
  share their kernel.  That is allowed, and only costs time.
* Without FEAT_AFP an operation does not set the denormal flag of MXCSR, and a
  result is tiny if it is so before rounding, not after.  That can change the
  underflow flag, and with MXCSR.FTZ a result which rounds to the smallest
  normal number becomes 0.  ``tests/tcg/x86_64/fma.c`` tests for these.
* The sign and payload of a NaN from FMA can differ.
* With FEAT_AFP an FMA sets the denormal flag of MXCSR if one operand is a
  denormal and another is a NaN.  A processor does not in this case.
* Without FEAT_AFP the minimum or maximum with MXCSR.DAZ can be a denormal
  operand, not a zero.  TCG does the same.
* An access of 32 bytes to two pages can have written to the first one when it
  faults on the second.  TCG does the same.
* Gather instructions that fault begin from the start again.
* CPUID does not have what is in ``x86_tcg_hidden_features()``.  Other
  instructions work also if CPUID does not have them.

Limits
======

* The host needs macOS 15 and a 24 MHz clock.
* TCG has to use a thread for each vCPU, so there is no icount and no record and
  replay.
* Kernels must be 64-bit.  32-bit programs run in the engine if their segments
  are flat, 32-bit kernels on TCG.
* Debugging the guest, watchpoints, plugins, SVM and live migration use TCG for
  as long as they last.
* RAM has to be one block, without ``maxmem``, and end below 256 GB in the
  physical address space.  There can be 64 vCPUs.
* The time stamp counter runs at 1 GHz, so the engine is not used if
  ``tsc-frequency`` is something else.

Tests
=====

* ``tests/unit/test-hvdbt-translate.c``: what the rest relies on in the output
  of the translator, for random bytes.
* In ``tests/tcg/x86_64/system``, each with and without the engine:

  * ``paging.c``: rights, privilege levels, invalidation and code that changes,
    compared with the architecture.
  * ``paging-random.c``: random changes of page tables, each with no more than
    the invalidation that it needs, compared with a walk in software.
  * ``paging-smp.c``: several vCPUs map, write and execute the same pages.
  * ``paging-history.c``: what an operation costs does not depend on what was
    done before.
  * ``segments.c``: segment registers with a base in 32-bit code.
  * ``vga-memory.c``: memory of the display that is mapped, written and
    unmapped.
* ``tests/functional/x86_64/test_tuxrun.py`` boots Linux with it.
