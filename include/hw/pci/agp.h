/*
 * AGP host bridges
 *
 * An AGP card addresses system memory through an aperture that the host
 * bridge translates with a page table in memory (the GART). On the machines
 * emulated here only the card uses the aperture, so there is no address space
 * for it: the card asks its bridge.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_PCI_AGP_H
#define HW_PCI_AGP_H

#include "hw/pci/pci_device.h"
#include "qom/object.h"

#define TYPE_AGP_BRIDGE "agp-bridge"
typedef struct AGPBridge AGPBridge;
typedef struct AGPBridgeClass AGPBridgeClass;
DECLARE_CLASS_CHECKERS(AGPBridgeClass, AGP_BRIDGE, TYPE_AGP_BRIDGE)
#define AGP_BRIDGE(obj) INTERFACE_CHECK(AGPBridge, (obj), TYPE_AGP_BRIDGE)

struct AGPBridgeClass {
    InterfaceClass parent;

    /*
     * Translate an AGP bus address into a system address; false if it is
     * outside of the aperture or not mapped. The translation is good for the
     * rest of the 4 KiB page. May be called without the BQL.
     */
    bool (*translate)(AGPBridge *bridge, uint32_t agp_addr, dma_addr_t *addr);
};

/* The bridge that dev, a card, sits behind, or NULL. */
AGPBridge *agp_find_bridge(PCIDevice *dev);

bool agp_translate(AGPBridge *bridge, uint32_t agp_addr, dma_addr_t *addr);

#endif
