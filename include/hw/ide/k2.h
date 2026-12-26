/*
 * The disk controllers of the Power Mac G5
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_IDE_K2_H
#define HW_IDE_K2_H

#include "hw/ide/pci.h"
#include "hw/misc/macio/macio.h"
#include "hw/ppc/mac_dbdma.h"
#include "qom/object.h"

/* The ATA-100 of the K2, with a DBDMA channel of its own */
#define TYPE_K2_ATA "k2-ata"
OBJECT_DECLARE_SIMPLE_TYPE(K2ATAState, K2_ATA)

struct K2ATAState {
    PCIDevice parent_obj;

    MemoryRegion bar;
    MemoryRegion fcr_mem;
    DBDMAState dbdma;
    MACIOIDEState ide;
    uint32_t fcr;
    /* The drive interrupts through PCI, DMA through this */
    qemu_irq dma_irq;
};

/* ServerWorks/Broadcom SATA controller */
#define TYPE_K2_SATA "k2-sata"
OBJECT_DECLARE_SIMPLE_TYPE(K2SATAState, K2_SATA)

/* Ports with a connector, and those that have registers */
#define K2_SATA_NUM_PORTS 2
#define K2_SATA_NUM_REGS 4

struct K2SATAState {
    PCIIDEState parent_obj;

    MemoryRegion mmio;
    uint32_t serror[K2_SATA_NUM_REGS];
    uint32_t scontrol[K2_SATA_NUM_REGS];
    uint32_t sicr1[K2_SATA_NUM_REGS];
    uint32_t sicr2[K2_SATA_NUM_REGS];
    uint32_t sim[K2_SATA_NUM_REGS];
    uint32_t mdio[K2_SATA_NUM_REGS];
    uint32_t irq_pending;
    /* From a software reset to the next command */
    bool in_reset[K2_SATA_NUM_PORTS];
};

#endif
