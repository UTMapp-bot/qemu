/*
 * AGP host bridges
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/pci/agp.h"
#include "hw/pci/pci_bus.h"

static void agp_find(PCIBus *bus, PCIDevice *dev, void *opaque)
{
    AGPBridge **bridge = opaque;

    if (object_dynamic_cast(OBJECT(dev), TYPE_AGP_BRIDGE) &&
        pci_find_capability(dev, PCI_CAP_ID_AGP)) {
        *bridge = AGP_BRIDGE(dev);
    }
}

AGPBridge *agp_find_bridge(PCIDevice *dev)
{
    AGPBridge *bridge = NULL;
    PCIBus *bus = pci_get_bus(dev);

    pci_for_each_device(bus, pci_bus_num(bus), agp_find, &bridge);
    return bridge;
}

bool agp_translate(AGPBridge *bridge, uint32_t agp_addr, dma_addr_t *addr)
{
    return bridge && AGP_BRIDGE_GET_CLASS(bridge)->translate(bridge, agp_addr,
                                                             addr);
}

static const TypeInfo agp_bridge_info = {
    .name = TYPE_AGP_BRIDGE,
    .parent = TYPE_INTERFACE,
    .class_size = sizeof(AGPBridgeClass),
};

static void agp_register_types(void)
{
    type_register_static(&agp_bridge_info);
}

type_init(agp_register_types)
