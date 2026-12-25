/*
 * Built-in virtio-fs device, PCI version
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/core/qdev-properties.h"
#include "hw/virtio/virtio-fs.h"
#include "hw/virtio/virtio-pci.h"
#include "qemu/module.h"
#include "qom/object.h"

typedef struct VirtIOFSPCI VirtIOFSPCI;

#define TYPE_VIRTIO_FS_PCI "virtio-fs-pci-base"
DECLARE_INSTANCE_CHECKER(VirtIOFSPCI, VIRTIO_FS_PCI, TYPE_VIRTIO_FS_PCI)

struct VirtIOFSPCI {
    VirtIOPCIProxy parent_obj;
    VirtIOFS vdev;
};

static const Property virtio_fs_pci_properties[] = {
    DEFINE_PROP_UINT32("vectors", VirtIOPCIProxy, nvectors,
                       DEV_NVECTORS_UNSPECIFIED),
};

static void virtio_fs_pci_realize(VirtIOPCIProxy *vpci_dev, Error **errp)
{
    VirtIOFSPCI *dev = VIRTIO_FS_PCI(vpci_dev);

    if (vpci_dev->nvectors == DEV_NVECTORS_UNSPECIFIED) {
        /* One for each queue, with the high priority one, and for the config */
        vpci_dev->nvectors = dev->vdev.conf.num_request_queues + 2;
    }
    qdev_realize(DEVICE(&dev->vdev), BUS(&vpci_dev->bus), errp);
}

static void virtio_fs_pci_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    VirtioPCIClass *k = VIRTIO_PCI_CLASS(klass);
    PCIDeviceClass *pcidev_k = PCI_DEVICE_CLASS(klass);

    k->realize = virtio_fs_pci_realize;
    set_bit(DEVICE_CATEGORY_STORAGE, dc->categories);
    device_class_set_props(dc, virtio_fs_pci_properties);
    pcidev_k->class_id = PCI_CLASS_STORAGE_OTHER;
}

static void virtio_fs_pci_instance_init(Object *obj)
{
    VirtIOFSPCI *dev = VIRTIO_FS_PCI(obj);

    virtio_instance_init_common(obj, &dev->vdev, sizeof(dev->vdev),
                                TYPE_VIRTIO_FS);
}

static const VirtioPCIDeviceTypeInfo virtio_fs_pci_info = {
    .base_name = TYPE_VIRTIO_FS_PCI,
    .non_transitional_name = "virtio-fs-pci",
    .instance_size = sizeof(VirtIOFSPCI),
    .instance_init = virtio_fs_pci_instance_init,
    .class_init = virtio_fs_pci_class_init,
};

static void virtio_fs_pci_register(void)
{
    virtio_pci_types_register(&virtio_fs_pci_info);
}

type_init(virtio_fs_pci_register)
