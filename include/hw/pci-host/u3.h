/*
 * Apple U3, the memory controller and host bridge of the Power Mac G5
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_PCI_HOST_U3_H
#define HW_PCI_HOST_U3_H

#include "hw/core/sysbus.h"
#include "hw/pci/pci_bridge.h"
#include "hw/pci/pci_host.h"
#include "hw/core/or-irq.h"
#include "hw/ppc/openpic.h"
#include "qom/object.h"

/* Inputs of the interrupt controller in the K2, which the U3 is wired to */
#define U3_NUM_IRQS             64

/*
 * The bridges of the K2 are devices on HyperTransport. This is the number in
 * U3State::k2, with the device number on HyperTransport and what is behind it.
 */
enum {
    U3_K2_MACIO,                /* 3: mac-io, USB */
    U3_K2_SLOT,                 /* 4: a PCI slot */
    U3_K2_ATA,                  /* 5: ATA-100, FireWire */
    U3_K2_GMAC,                 /* 6: Ethernet */
    U3_K2_SATA,                 /* 7: SATA */
    U3_NUM_K2_BRIDGES
};

/* The DMA address relocation table */
#define TYPE_U3_DART "u3-dart"
OBJECT_DECLARE_SIMPLE_TYPE(U3DARTState, U3_DART)

struct U3DARTState {
    SysBusDevice parent_obj;

    MemoryRegion mem;
    IOMMUMemoryRegion iommu;
    AddressSpace as;
    uint32_t cntl;
    uint32_t excp;
};

#define TYPE_U3_AGP_HOST "u3-agp-host"
OBJECT_DECLARE_SIMPLE_TYPE(U3AGPHostState, U3_AGP_HOST)

struct U3AGPHostState {
    PCIHostState parent_obj;

    MemoryRegion pci_mmio;
    MemoryRegion pci_io;
    MemoryRegion pci_hole[2];
    qemu_irq irqs[5];
};

#define TYPE_U3_HT_HOST "u3-ht-host"
OBJECT_DECLARE_SIMPLE_TYPE(U3HTHostState, U3_HT_HOST)

struct U3HTHostState {
    PCIHostState parent_obj;

    MemoryRegion cfg;
    MemoryRegion self;
    MemoryRegion pci_mmio;
    MemoryRegion pci_io;
    MemoryRegion pci_hole[3];
    PCIBridge *k2[U3_NUM_K2_BRIDGES];
    qemu_irq irqs[U3_NUM_IRQS];
};

/* All of it; it maps itself into the system memory */
#define TYPE_U3 "u3"
OBJECT_DECLARE_SIMPLE_TYPE(U3State, U3)

struct U3State {
    SysBusDevice parent_obj;

    MemoryRegion regs;
    U3DARTState dart;
    U3AGPHostState agp;
    U3HTHostState ht;
    OpenPICState pic;
    /* Inputs of the PIC that both buses use */
    OrIRQState shared_irqs[4];
    qemu_irq irqs[U3_NUM_IRQS];
};

#endif
