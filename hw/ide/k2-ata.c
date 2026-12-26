/*
 * The ATA-100 of the K2, the I/O chip of the Power Mac G5
 *
 * This is the controller of the older Macs as a PCI device: a feature control
 * register, a DBDMA controller of which one channel is in use, and the taskfile.
 *
 * Based on the model by cat7, https://github.com/cat7/qemu
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/ide/k2.h"
#include "hw/pci/pci_device.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "qemu/module.h"

/* The status bit of the DBDMA channel that is the interrupt of the drive */
#define K2_ATA_DEVSTAT_IRQ  0x80

static uint64_t k2_ata_fcr_read(void *opaque, hwaddr addr, unsigned size)
{
    return addr ? 0 : K2_ATA(opaque)->fcr;
}

static void k2_ata_fcr_write(void *opaque, hwaddr addr, uint64_t val,
                             unsigned size)
{
    if (!addr) {
        K2_ATA(opaque)->fcr = val;
    }
}

static const MemoryRegionOps k2_ata_fcr_ops = {
    .read = k2_ata_fcr_read,
    .write = k2_ata_fcr_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void k2_ata_set_ide_irq(void *opaque, int n, int level)
{
    K2ATAState *s = opaque;

    DBDMA_set_devstat(&s->dbdma, 0, level ? K2_ATA_DEVSTAT_IRQ : 0);
    pci_set_irq(PCI_DEVICE(s), level);
}

static void k2_ata_set_dma_irq(void *opaque, int n, int level)
{
    qemu_set_irq(K2_ATA(opaque)->dma_irq, level);
}

static void k2_ata_realize(PCIDevice *d, Error **errp)
{
    K2ATAState *s = K2_ATA(d);
    DeviceState *dev = DEVICE(d);
    SysBusDevice *dbdma = SYS_BUS_DEVICE(&s->dbdma);
    SysBusDevice *ide = SYS_BUS_DEVICE(&s->ide);

    pci_config_set_interrupt_pin(d->config, 1);

    if (!sysbus_realize(dbdma, errp)) {
        return;
    }
    DBDMA_set_address_space(&s->dbdma, pci_device_iommu_address_space(d));
    /* The channel has the line of the drive's interrupt from the start */
    DBDMA_set_devstat(&s->dbdma, 0, 0);

    object_property_set_link(OBJECT(ide), "dbdma", OBJECT(dbdma), &error_abort);
    macio_ide_register_dma(&s->ide);
    if (!sysbus_realize(ide, errp)) {
        return;
    }
    qdev_init_gpio_in_named(dev, k2_ata_set_ide_irq, "ide-irq", 1);
    qdev_init_gpio_in_named(dev, k2_ata_set_dma_irq, "dma-irq", 1);
    sysbus_connect_irq(ide, 0, qdev_get_gpio_in_named(dev, "ide-irq", 0));
    sysbus_connect_irq(ide, 1, qdev_get_gpio_in_named(dev, "dma-irq", 0));

    memory_region_init(&s->bar, OBJECT(s), "k2-ata", 0x4000);
    memory_region_init_io(&s->fcr_mem, OBJECT(s), &k2_ata_fcr_ops, s,
                          "k2-ata-fcr", 0x1000);
    memory_region_add_subregion(&s->bar, 0x0000, &s->fcr_mem);
    memory_region_add_subregion(&s->bar, 0x1000,
                                sysbus_mmio_get_region(dbdma, 0));
    memory_region_add_subregion(&s->bar, 0x2000,
                                sysbus_mmio_get_region(ide, 0));
    pci_register_bar(d, 0, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->bar);
}

static void k2_ata_reset(DeviceState *dev)
{
    K2_ATA(dev)->fcr = 0;
}

static void k2_ata_init(Object *obj)
{
    K2ATAState *s = K2_ATA(obj);

    object_initialize_child(obj, "dbdma", &s->dbdma, TYPE_MAC_DBDMA);
    object_initialize_child(obj, "ide", &s->ide, TYPE_MACIO_IDE);
    qdev_init_gpio_out_named(DEVICE(obj), &s->dma_irq, "dma", 1);
}

static const VMStateDescription vmstate_k2_ata = {
    .name = TYPE_K2_ATA,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj, K2ATAState),
        VMSTATE_UINT32(fcr, K2ATAState),
        VMSTATE_END_OF_LIST()
    }
};

static void k2_ata_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(oc);

    k->realize = k2_ata_realize;
    k->vendor_id = PCI_VENDOR_ID_APPLE;
    k->device_id = PCI_DEVICE_ID_APPLE_K2_ATA;
    k->class_id = PCI_CLASS_OTHERS << 8;
    dc->vmsd = &vmstate_k2_ata;
    dc->user_creatable = false;
    device_class_set_legacy_reset(dc, k2_ata_reset);
    set_bit(DEVICE_CATEGORY_STORAGE, dc->categories);
}

static const TypeInfo k2_ata_types[] = {
    {
        .name = TYPE_K2_ATA,
        .parent = TYPE_PCI_DEVICE,
        .instance_size = sizeof(K2ATAState),
        .instance_init = k2_ata_init,
        .class_init = k2_ata_class_init,
        .interfaces = (const InterfaceInfo[]) {
            { INTERFACE_CONVENTIONAL_PCI_DEVICE },
            { },
        },
    },
};

DEFINE_TYPES(k2_ata_types)
