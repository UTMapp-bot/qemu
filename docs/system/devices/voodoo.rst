3dfx Voodoo Graphics and Voodoo2
--------------------------------

The devices ``voodoo`` and ``voodoo2`` emulate the first two generations of
3dfx cards at register level.  Many DOS and Windows 9x games from 1996 to 1999
support them, through the Glide library, through Direct3D, or through OpenGL.

Guests use the original drivers.  DOS games often have the driver linked into
the program and need nothing else.  Windows and Linux need the driver for the
card.

The cards only do 3D.  They need a VGA card in the same machine:

.. parsed-literal::

  |qemu_system_x86| -M pc -vga cirrus -device voodoo ...

On the real hardware, the monitor cable runs from the VGA card through the
Voodoo card, which shows either picture.  QEMU does the same: the picture of
the Voodoo replaces the one of the VGA card as long as a program uses the card.
This works with VGA cards that draw their picture when the display is refreshed,
such as ``VGA``, ``cirrus-vga`` and ``vmware-svga``.

All drawing is done by the CPU of the host, in threads of their own, so that no
support for OpenGL is needed.

Properties
==========

``fbmem``
  Frame buffer memory in MiB: 1, 2 or 4.  The default is 2 for ``voodoo`` and 4
  for ``voodoo2``.

``texmem``
  Memory of each texture unit in MiB: 1, 2 or 4.  The default is 2 for
  ``voodoo`` and 4 for ``voodoo2``.  Some early games do not work with more
  than 2.

``tmus``
  Number of texture units: 1 or 2.  The default is 1 for ``voodoo`` and 2 for
  ``voodoo2``.

``render-threads``
  Number of threads that draw, up to 8.  The default, 0, chooses a number that
  suits the host.

``vga-passthrough``
  If this is ``off``, the card has a display of its own instead of sharing the
  one of the VGA card.  The default is ``on``.

Limitations
===========

Not emulated are the operation of two cards as a pair (SLI), interlaced video
modes, the anti-aliasing filter of the video output, planar YUV textures in the
command FIFO of the Voodoo2, and the interrupts for the horizontal
retrace.
