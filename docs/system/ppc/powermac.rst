PowerMac family boards (``g3beige``, ``mac99``, ``powermac7_3``)
==================================================================

Use the executable ``qemu-system-ppc`` to simulate a complete PowerMac
PowerPC system, or ``qemu-system-ppc64`` for one with a 64-bit CPU.

- ``g3beige``              Heathrow based PowerMac
- ``mac99``                Mac99 based PowerMac
- ``powermac7_3``          Power Mac G5, see below

Supported devices
-----------------

QEMU emulates the following PowerMac peripherals:

 *  UniNorth or Grackle PCI Bridge
 *  PCI VGA compatible card with VESA Bochs Extensions
 *  ATI Radeon 9700 with 3D acceleration (not on ``g3beige``, see below)
 *  2 PMAC IDE interfaces with hard disk and CD-ROM support
 *  NE2000 PCI adapters
 *  Non Volatile RAM
 *  VIA-CUDA with ADB keyboard and mouse.
 *  Screamer (AWACS) sound chip. ``-machine audiodev=ID`` selects its host
    audio backend; without one the chip is present but silent.


Machine options for ``mac99``
-----------------------------

``via=cuda|pmu|pmu-adb``
   The chip for the keyboard, the mouse and the power. The default is ``cuda``.

``cpu-mhz=N``
   The speed of the CPU that the guest is told, 900 by default. It does not
   change how fast the guest runs.

``core99-nvram=on|off``
   NVRAM like that of a real machine, off by default. Mac OS X needs it to read
   and set the variables, which the installer does in its last step. The
   variables from ``-prom-env`` are back after each restart of the guest. A
   saved state can only be loaded with the same setting.

Mouse pointer of Mac OS 9
-------------------------

Mac OS 9 draws the pointer into the picture, so each movement is an update of
the screen. With ``-device VGA,mac-accel=on`` the guest gets another video
driver, ``qemu_vga_accel.ndrv``, which leaves the pointer to the display of the
host. The driver also offers more resolutions. Mac OS X keeps its own pointer.

Missing devices
---------------

 * To be identified

Firmware
--------

Since version 0.9.1, QEMU uses OpenBIOS https://www.openbios.org/ for
the g3beige and mac99 PowerMac and the 40p machines. OpenBIOS is a free
(GPL v2) portable firmware implementation. The goal is to implement a
100% IEEE 1275-1994 (referred to as Open Firmware) compliant firmware.

Power Mac G5
------------

``powermac7_3`` is a Power Mac G5 of 2004 for Mac OS X 10.4 and 10.5::

  qemu-system-ppc64 -M powermac7_3 -smp 2 -m 2G \
      -drive if=mtd,format=qcow2,file=nvram.qcow2 \
      -drive file=disk.qcow2 -cdrom install.iso -boot d

It has

 *  up to four PowerPC 970FX CPUs
 *  the U3 host bridge with an AGP slot and an IOMMU, and the K2 I/O chip
 *  two SATA ports for hard disks, ``sata.0`` and ``sata.1``, and an ATA-100
    bus, ``ide.0``, for optical drives
 *  Ethernet (``sungem``), two USB 1.1 controllers and sound
 *  NVRAM, with which Mac OS X can set the startup disk

The NVRAM lasts as long as QEMU runs. With a drive for it (``if=mtd``, 16 KiB)
it is kept; a new one has to be empty. ``-prom-env`` only sets variables of a new
one.

RAM beyond 2 GiB is at 4 GiB. PCI cards go to the bus of the AGP slot,
``pci.0``.

The machine starts ``openbios-ppc-g5``, which is OpenBIOS with support for it.
The one for ``mac99`` does not work. ``mac99`` with a 64-bit CPU stays what it
was, a machine with the devices of a G4, for Linux.

ATI Radeon graphics
-------------------

``ati-vga`` has a model of the ATI Radeon R100, the Radeon PCI card for the
Mac. It has the 2D engine, the command processor and the 3D engine with
transformation and lighting. 3D graphics need a host with EGL and OpenGL ES
3.0, everything else works without it.

The card has its own firmware image, because OpenBIOS has to set the mode:

.. code-block:: bash

  qemu-system-ppc -M mac99 -vga none \
      -device ati-vga,model=r100,vgamem_mb=32,romfile= \
      -bios openbios-ppc-r100

The disc of Mac OS 9.2.1 has a driver for the card. The monitor has the size that
``-g`` sets, or ``xres`` and ``yres`` of the device.

``guest_hwcursor=on`` draws the cursor into the picture and not with the one
of the display. Snapshots and migration are not supported with this model.

ATI Radeon 9700
---------------

``ati-radeon-9700`` is a model of a graphics card for which Mac OS X 10.4 and
10.5 have a driver: with it, the window system and OpenGL programs draw with
the GPU of the host. It needs firmware that knows the card and a machine with
an AGP bus::

  qemu-system-ppc -M mac99,via=pmu,agp=on -bios openbios-ppc-r300 \
      -vga none -device ati-radeon-9700 ...

The firmware of the Power Mac G5 knows the card already::

  qemu-system-ppc64 -M powermac7_3 -vga none -device ati-radeon-9700 ...

The card brings its own boot driver for Mac OS, ``qemu_vga_r300.ndrv``, which
replaces ``qemu_vga.ndrv``.

The driver ``radeon`` of Linux works as well, on any machine with a PCI bus,
with the microcode for the card from the firmware packages of the
distribution.

The properties of the device are:

``vgamem_mb``
  Video memory in MiB: 64, 128 (the default) or 256.

``renderer``
  ``metal`` draws with the GPU and needs a Mac with Apple silicon, or an iOS
  device. ``software`` draws with the CPU; it is slow and meant for tests.
  Without this property the device uses the GPU if it can.

``agp``
  Whether the card has the AGP capability. It has no effect on a bus without
  an AGP bridge.

Not implemented: multisampling (the buffers have one sample per pixel), the
second display controller, the video overlay and the video decoder.
