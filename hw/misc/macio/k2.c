/*
 * The mac-io part of the K2, the I/O chip of the Power Mac G5
 *
 * Like the KeyLargo of a G4 it has an interrupt controller, a DBDMA controller,
 * serial ports, GPIOs and the PMU. An I2C controller and an I2S cell take the
 * place of the Screamer. ATA is a PCI device of its own.
 *
 * Based on the model by cat7, https://github.com/cat7/qemu
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/audio/tas3004.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/misc/macio/macio.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "qemu/module.h"

static bool k2_macio_realize_child(MacIOState *s, void *child, hwaddr addr,
                                   Error **errp)
{
    SysBusDevice *sbd = SYS_BUS_DEVICE(child);

    if (!qdev_realize(DEVICE(sbd), BUS(&s->macio_bus), errp)) {
        return false;
    }
    memory_region_add_subregion(&s->bar, addr, sysbus_mmio_get_region(sbd, 0));
    return true;
}

static void k2_macio_realize(PCIDevice *d, Error **errp)
{
    MacIOState *s = MACIO(d);
    K2MacIOState *ks = K2_MACIO(d);
    DeviceState *pic = DEVICE(&ks->pic);
    I2CSlave *codec;

    pci_config_set_revision(d->config, 0x60);

    if (!macio_common_realize(d, errp)) {
        return;
    }
    DBDMA_set_address_space(&s->dbdma, pci_device_iommu_address_space(d));

    qdev_prop_set_uint32(pic, "model", OPENPIC_MODEL_KEYLARGO);
    if (!k2_macio_realize_child(s, &ks->pic, 0x40000, errp)) {
        return;
    }

    sysbus_connect_irq(SYS_BUS_DEVICE(&s->escc), 0,
                       qdev_get_gpio_in(pic, K2_ESCCB_IRQ));
    sysbus_connect_irq(SYS_BUS_DEVICE(&s->escc), 1,
                       qdev_get_gpio_in(pic, K2_ESCCA_IRQ));

    macio_add_timer(s);

    qdev_prop_set_uint32(DEVICE(&ks->gpio), "cpu-reset-gpio",
                         K2_CPU_RESET_GPIO);
    qdev_prop_set_uint32(DEVICE(&ks->gpio), "timebase-gpio", K2_TIMEBASE_GPIO);
    if (!k2_macio_realize_child(s, &ks->gpio, 0x50, errp)) {
        return;
    }
    sysbus_connect_irq(SYS_BUS_DEVICE(&ks->gpio), 1,
                       qdev_get_gpio_in(pic, K2_EXTINT_GPIO1));
    sysbus_connect_irq(SYS_BUS_DEVICE(&ks->gpio), 9,
                       qdev_get_gpio_in(pic, K2_EXTINT_GPIO9));

    object_property_set_link(OBJECT(&s->pmu), "gpio", OBJECT(&ks->gpio),
                             &error_abort);
    qdev_prop_set_bit(DEVICE(&s->pmu), "has-adb", false);
    if (!k2_macio_realize_child(s, &s->pmu, 0x16000, errp)) {
        return;
    }
    sysbus_connect_irq(SYS_BUS_DEVICE(&s->pmu), 0,
                       qdev_get_gpio_in(pic, K2_PMU_IRQ));

    if (!k2_macio_realize_child(s, &ks->i2c, 0x18000, errp)) {
        return;
    }
    sysbus_connect_irq(SYS_BUS_DEVICE(&ks->i2c), 0,
                       qdev_get_gpio_in(pic, K2_I2C_IRQ));
    codec = i2c_slave_create_simple(ks->i2c.bus, TYPE_TAS3004, 0x35);

    object_property_set_link(OBJECT(&ks->i2s), "codec", OBJECT(codec),
                             &error_abort);
    if (!k2_macio_realize_child(s, &ks->i2s, 0x24, errp)) {
        return;
    }
    memory_region_add_subregion(&s->bar, 0x10000,
                                sysbus_mmio_get_region(SYS_BUS_DEVICE(&ks->i2s),
                                                       1));
    sysbus_connect_irq(SYS_BUS_DEVICE(&ks->i2s), 0,
                       qdev_get_gpio_in(pic, K2_I2S_TX_DMA_IRQ));
    sysbus_connect_irq(SYS_BUS_DEVICE(&ks->i2s), 1,
                       qdev_get_gpio_in(pic, K2_I2S_RX_DMA_IRQ));
    k2_i2s_register_dma(&ks->i2s, &s->dbdma, 0, 2);
}

static void k2_macio_init(Object *obj)
{
    MacIOState *s = MACIO(obj);
    K2MacIOState *ks = K2_MACIO(obj);

    object_initialize_child(obj, "pic", &ks->pic, TYPE_OPENPIC);
    object_initialize_child(obj, "gpio", &ks->gpio, TYPE_MACIO_GPIO);
    object_initialize_child(obj, "pmu", &s->pmu, TYPE_VIA_PMU);
    object_initialize_child(obj, "i2c", &ks->i2c, TYPE_KEYWEST_I2C);
    object_initialize_child(obj, "i2s", &ks->i2s, TYPE_K2_I2S);
}

static const VMStateDescription vmstate_k2_macio = {
    .name = "macio-k2",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj.parent, K2MacIOState),
        VMSTATE_END_OF_LIST()
    }
};

static void k2_macio_class_init(ObjectClass *oc, const void *data)
{
    PCIDeviceClass *pdc = PCI_DEVICE_CLASS(oc);
    DeviceClass *dc = DEVICE_CLASS(oc);

    pdc->realize = k2_macio_realize;
    pdc->device_id = PCI_DEVICE_ID_APPLE_K2_MACIO;
    dc->vmsd = &vmstate_k2_macio;
    dc->user_creatable = false;
}

static const TypeInfo k2_macio_types[] = {
    {
        .name = TYPE_K2_MACIO,
        .parent = TYPE_MACIO,
        .instance_size = sizeof(K2MacIOState),
        .instance_init = k2_macio_init,
        .class_init = k2_macio_class_init,
    },
};

DEFINE_TYPES(k2_macio_types)
