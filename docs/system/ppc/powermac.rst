PowerMac family boards (``g3beige``, ``mac99``)
==================================================================

Use the executable ``qemu-system-ppc`` to simulate a complete PowerMac
PowerPC system.

- ``g3beige``              Heathrow based PowerMac
- ``mac99``                Mac99 based PowerMac

Supported devices
-----------------

QEMU emulates the following PowerMac peripherals:

 *  UniNorth or Grackle PCI Bridge
 *  PCI VGA compatible card with VESA Bochs Extensions
 *  2 PMAC IDE interfaces with hard disk and CD-ROM support
 *  NE2000 PCI adapters
 *  Non Volatile RAM
 *  VIA-CUDA with ADB keyboard and mouse.


Missing devices
---------------

 * To be identified

Firmware
--------

Since version 0.9.1, QEMU uses OpenBIOS https://www.openbios.org/ for
the g3beige and mac99 PowerMac and the 40p machines. OpenBIOS is a free
(GPL v2) portable firmware implementation. The goal is to implement a
100% IEEE 1275-1994 (referred to as Open Firmware) compliant firmware.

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
