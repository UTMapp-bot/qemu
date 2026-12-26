/*
 * Apple U3, the memory controller and host bridge of the Power Mac G5
 *
 * It has a PCI host for the AGP slot and one for HyperTransport, on which the
 * K2, the I/O chip, appears as five PCI bridges. DMA from both goes through the
 * DART, an IOMMU. AGP cards also have the GART in the AGP host.
 *
 * Based on the model by cat7, https://github.com/cat7/qemu, and with parts of
 * uninorth.c, which has the notice of its MIT licence:
 * Copyright (c) 2006 Fabrice Bellard
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/pci-host/u3.h"
#include "hw/pci-host/uninorth.h"
#include "hw/pci/agp.h"
#include "hw/pci/pci_bridge.h"
#include "hw/pci/pci_host.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/range.h"
#include "qemu/units.h"
#include "system/address-spaces.h"
#include "system/memory_cached.h"
#include "trace.h"

/* The version that Linux and Mac OS X find in a PowerMac7,3: 2.3 */
#define U3_VERSION          0x33

#define U3_REGS_BASE        0xf8000000
#define U3_DART_BASE        0xf8033000
#define U3_PIC_BASE         0xf8040000
#define U3_HT_SELF_BASE     0xf8070000

/* The interrupt controller in the U3 is an input of the one in the K2 */
#define U3_PIC_IRQ          0x38

/*
 * A page of 4 KiB from a table of 32-bit big-endian entries, which must be in
 * RAM: @mask is what an entry has of the page number, and bit 31 says that it
 * is valid. Works without the BQL.
 */
static bool u3_read_entry(hwaddr entry_addr, uint32_t mask, hwaddr *page)
{
    MemoryRegionCache cache;
    uint32_t entry = 0;

    RCU_READ_LOCK_GUARD();
    if (address_space_cache_init(&cache, &address_space_memory, entry_addr, 4,
                                 false) == 4 && cache.ptr) {
        entry = ldl_be_phys_cached(&cache, 0);
    }
    address_space_cache_destroy(&cache);
    *page = (hwaddr)(entry & mask) << 12;
    return entry & 0x80000000;
}

/* DART */

#define DART_SIZE               0x7000
#define DART_CNTL               0x00
#define DART_CNTL_BASE          0xfffff000
#define DART_CNTL_FLUSH         0x00000400
#define DART_CNTL_ENABLE        0x00000200
#define DART_CNTL_PAGES         0x000001ff
#define DART_EXCP               0x10
#define DART_ENTRY_PAGE         0x00ffffff

#define TYPE_U3_DART_IOMMU "u3-dart-iommu"

static IOMMUTLBEntry u3_dart_translate(IOMMUMemoryRegion *iommu, hwaddr addr,
                                       IOMMUAccessFlags flag, int iommu_idx)
{
    U3DARTState *s = container_of(iommu, U3DARTState, iommu);
    uint32_t cntl = qatomic_read(&s->cntl);
    hwaddr page = addr >> 12;
    /* The size is in pages of 1024 entries. 0 is the largest. */
    uint32_t entries = ((cntl & DART_CNTL_PAGES) ?: DART_CNTL_PAGES + 1) * 1024;
    IOMMUTLBEntry ret = {
        .target_as = &address_space_memory,
        .iova = addr & ~0xfffull,
        .translated_addr = addr & ~0xfffull,
        .addr_mask = 0xfff,
        .perm = IOMMU_RW,
    };

    if (!(cntl & DART_CNTL_ENABLE)) {
        return ret;
    }
    /* The register has the page number of the table */
    if (page >= entries ||
        !u3_read_entry(((hwaddr)(cntl & DART_CNTL_BASE)) + page * 4,
                       DART_ENTRY_PAGE, &ret.translated_addr)) {
        qemu_log_mask(LOG_GUEST_ERROR, "u3-dart: bus address 0x%" HWADDR_PRIx
                      " is not mapped\n", addr);
        qatomic_set(&s->excp, page);
        ret.perm = IOMMU_NONE;
    }
    return ret;
}

static uint64_t u3_dart_read(void *opaque, hwaddr addr, unsigned size)
{
    U3DARTState *s = opaque;

    switch (addr) {
    case DART_CNTL:
        return s->cntl;
    case DART_EXCP:
        return qatomic_read(&s->excp);
    default:
        return 0;
    }
}

static void u3_dart_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
    U3DARTState *s = opaque;

    trace_u3_dart_write(addr, val);
    switch (addr) {
    case DART_CNTL:
        /* There is no TLB, so a flush is done at once */
        qatomic_set(&s->cntl, val & ~DART_CNTL_FLUSH);
        break;
    case DART_EXCP:
        qatomic_set(&s->excp, 0);
        break;
    }
}

static const MemoryRegionOps u3_dart_ops = {
    .read = u3_dart_read,
    .write = u3_dart_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static AddressSpace *u3_dart_get_address_space(PCIBus *bus, void *opaque,
                                               int devfn)
{
    return &U3_DART(opaque)->as;
}

static const PCIIOMMUOps u3_dart_iommu_ops = {
    .get_address_space = u3_dart_get_address_space,
};

static void u3_dart_reset(DeviceState *dev)
{
    U3DARTState *s = U3_DART(dev);

    qatomic_set(&s->cntl, 0);
    qatomic_set(&s->excp, 0);
}

static void u3_dart_init(Object *obj)
{
    U3DARTState *s = U3_DART(obj);

    memory_region_init_io(&s->mem, obj, &u3_dart_ops, s, TYPE_U3_DART,
                          DART_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mem);
    memory_region_init_iommu(&s->iommu, sizeof(s->iommu), TYPE_U3_DART_IOMMU,
                             obj, TYPE_U3_DART_IOMMU, UINT64_MAX);
    address_space_init(&s->as, MEMORY_REGION(&s->iommu), TYPE_U3_DART);
}

static const VMStateDescription vmstate_u3_dart = {
    .name = TYPE_U3_DART,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(cntl, U3DARTState),
        VMSTATE_UINT32(excp, U3DARTState),
        VMSTATE_END_OF_LIST()
    }
};

static void u3_dart_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->vmsd = &vmstate_u3_dart;
    dc->user_creatable = false;
    device_class_set_legacy_reset(dc, u3_dart_reset);
}

static void u3_dart_iommu_class_init(ObjectClass *oc, const void *data)
{
    IOMMU_MEMORY_REGION_CLASS(oc)->translate = u3_dart_translate;
}

/* AGP */

/* The one slot has an interrupt of its own; the others are not on a real U3 */
#define U3_AGP_SLOT             0x10
#define U3_AGP_SLOT_IRQ         0x30
#define U3_AGP_SWIZZLED_IRQ     0x1b

#define U3_AGP_CAP              0x80
#define U3_AGP_GART_BASE        0x8c    /* table | size in units of 4 MiB */
#define U3_AGP_BASE             0x90    /* aperture, in the top 4 bits */
#define U3_AGP_GART_CTRL        0x94
#define   U3_AGP_GART_INV       0x00000001
#define   U3_AGP_GART_EN        0x00000100
#define U3_AGP_INTERNAL_STATUS  0x98
#define   U3_AGP_IDLE           0x00000001
#define U3_AGP_DUMMY_PAGE       0xa4

#define AGP_STATUS_MODE3        (1u << 3)

#define TYPE_U3_AGP_PCI "u3-agp-gart"
OBJECT_DECLARE_SIMPLE_TYPE(U3AGPPCIState, U3_AGP_PCI)

struct U3AGPPCIState {
    PCIDevice parent_obj;

    /* copies of the registers, for agp_translate() on any thread */
    uint32_t gart_base, agp_base, gart_ctrl, dummy_page;
};

static bool u3_agp_translate(AGPBridge *b, uint32_t agp_addr, dma_addr_t *addr)
{
    U3AGPPCIState *s = U3_AGP_PCI(b);
    uint32_t gart_base = qatomic_read(&s->gart_base);
    uint32_t agp_base = qatomic_read(&s->agp_base);
    uint32_t dummy = qatomic_read(&s->dummy_page);
    uint32_t offset = agp_addr - (agp_base & 0xf0000000);
    /* The low bits of this register are the upper ones of the table */
    hwaddr table = (gart_base & 0xfffff000) | (hwaddr)(agp_base & 0xf) << 32;
    hwaddr page;

    if (!(qatomic_read(&s->gart_ctrl) & U3_AGP_GART_EN) ||
        offset >= (uint64_t)(gart_base & 0xfff) * 4 * MiB) {
        return false;
    }
    if (!u3_read_entry(table + (offset >> 12) * 4, 0x7fffffff, &page)) {
        if (!dummy) {
            return false;
        }
        page = (hwaddr)dummy << 12;
    }
    *addr = page | (agp_addr & 0xfff);
    return true;
}

static void u3_agp_update(U3AGPPCIState *s)
{
    uint8_t *config = PCI_DEVICE(s)->config;

    qatomic_set(&s->gart_base, pci_get_long(config + U3_AGP_GART_BASE));
    qatomic_set(&s->agp_base, pci_get_long(config + U3_AGP_BASE));
    qatomic_set(&s->gart_ctrl, pci_get_long(config + U3_AGP_GART_CTRL));
    qatomic_set(&s->dummy_page, pci_get_long(config + U3_AGP_DUMMY_PAGE));
}

static void u3_agp_pci_config_write(PCIDevice *d, uint32_t addr, uint32_t val,
                                    int len)
{
    pci_default_write_config(d, addr, val, len);
    /* Nothing is cached here, so there is nothing to invalidate */
    d->config[U3_AGP_GART_CTRL] &= ~U3_AGP_GART_INV;
    u3_agp_update(U3_AGP_PCI(d));
}

static void u3_agp_find_agp2(PCIBus *bus, PCIDevice *dev, void *opaque)
{
    uint8_t cap = pci_find_capability(dev, PCI_CAP_ID_AGP);
    bool *agp2 = opaque;

    if (cap && !object_dynamic_cast(OBJECT(dev), TYPE_U3_AGP_PCI) &&
        !(pci_get_long(dev->config + cap + PCI_AGP_STATUS) &
          AGP_STATUS_MODE3)) {
        *agp2 = true;
    }
}

/*
 * The card in the slot decides about the mode, and the same bits are other
 * rates in each: 1x, 2x and 4x with AGP 2.0, and 4x and 8x with AGP 3.0.
 */
static uint32_t u3_agp_pci_config_read(PCIDevice *d, uint32_t addr, int len)
{
    if (ranges_overlap(addr, len, U3_AGP_CAP + PCI_AGP_STATUS, 4)) {
        uint32_t status = 0x1f000000 | PCI_AGP_STATUS_SBA |
                          PCI_AGP_STATUS_RATE2 | PCI_AGP_STATUS_RATE1;
        PCIBus *bus = pci_get_bus(d);
        bool agp2 = false;

        pci_for_each_device(bus, pci_bus_num(bus), u3_agp_find_agp2, &agp2);
        status |= agp2 ? PCI_AGP_STATUS_RATE4 : AGP_STATUS_MODE3;
        pci_set_long(d->config + U3_AGP_CAP + PCI_AGP_STATUS, status);
    }
    return pci_default_read_config(d, addr, len);
}

static void u3_agp_pci_reset(DeviceState *dev)
{
    uint8_t *config = PCI_DEVICE(dev)->config;

    pci_set_long(config + U3_AGP_CAP + PCI_AGP_COMMAND, 0);
    pci_set_long(config + U3_AGP_GART_BASE, 0);
    pci_set_long(config + U3_AGP_BASE, 0);
    pci_set_long(config + U3_AGP_GART_CTRL, 0);
    pci_set_long(config + U3_AGP_DUMMY_PAGE, 0);
    u3_agp_update(U3_AGP_PCI(dev));
}

static void u3_agp_pci_realize(PCIDevice *d, Error **errp)
{
    /* Mac OS X has no driver for the card without this */
    int cap = pci_add_capability(d, PCI_CAP_ID_AGP, U3_AGP_CAP, PCI_AGP_SIZEOF,
                                 errp);

    if (cap < 0) {
        return;
    }
    d->config[PCI_CACHE_LINE_SIZE] = 0x08;
    d->config[PCI_LATENCY_TIMER] = 0x10;
    d->config[cap + PCI_AGP_VERSION] = 0x30;
    /* Each read finds this out again, so it is not compared after a migration */
    pci_set_long(d->cmask + cap + PCI_AGP_STATUS, 0);
    pci_set_long(d->wmask + cap + PCI_AGP_COMMAND, 0xffffffff);

    /* Address select: 0x90000000 to 0x9fffffff */
    pci_set_long(d->config + 0x48, 1u << (16 + 9));
    pci_set_long(d->wmask + 0x48, 0);

    pci_set_long(d->wmask + U3_AGP_GART_BASE, 0xffffffff);
    pci_set_long(d->wmask + U3_AGP_BASE, 0xffffffff);
    pci_set_long(d->wmask + U3_AGP_GART_CTRL, 0xffffffff);
    pci_set_long(d->wmask + U3_AGP_DUMMY_PAGE, 0xffffffff);
    pci_set_long(d->config + U3_AGP_INTERNAL_STATUS, U3_AGP_IDLE);
    pci_set_long(d->wmask + U3_AGP_INTERNAL_STATUS, 0);
}

static int u3_agp_pci_post_load(void *opaque, int version_id)
{
    u3_agp_update(opaque);
    return 0;
}

static const VMStateDescription vmstate_u3_agp_pci = {
    .name = TYPE_U3_AGP_PCI,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = u3_agp_pci_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj, U3AGPPCIState),
        VMSTATE_END_OF_LIST()
    }
};

static void u3_agp_pci_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(oc);

    AGP_BRIDGE_CLASS(oc)->translate = u3_agp_translate;
    k->realize = u3_agp_pci_realize;
    k->config_read = u3_agp_pci_config_read;
    k->config_write = u3_agp_pci_config_write;
    k->vendor_id = PCI_VENDOR_ID_APPLE;
    k->device_id = PCI_DEVICE_ID_APPLE_U3_AGP;
    k->class_id = PCI_CLASS_BRIDGE_HOST;
    dc->vmsd = &vmstate_u3_agp_pci;
    dc->user_creatable = false;
    device_class_set_legacy_reset(dc, u3_agp_pci_reset);
}

static int u3_agp_map_irq(PCIDevice *d, int pin)
{
    int slot = PCI_SLOT(d->devfn);

    return slot == U3_AGP_SLOT ? 4 : (slot + pin) & 3;
}

static void u3_agp_set_irq(void *opaque, int n, int level)
{
    qemu_set_irq(U3_AGP_HOST(opaque)->irqs[n], level);
}

static void u3_agp_host_realize(DeviceState *dev, Error **errp)
{
    U3AGPHostState *s = U3_AGP_HOST(dev);
    PCIHostState *h = PCI_HOST_BRIDGE(dev);

    h->bus = pci_register_root_bus(dev, NULL, u3_agp_set_irq, u3_agp_map_irq,
                                   s, &s->pci_mmio, &s->pci_io,
                                   PCI_DEVFN(11, 0), ARRAY_SIZE(s->irqs),
                                   TYPE_PCI_BUS);
    pci_create_simple(h->bus, PCI_DEVFN(11, 0), TYPE_U3_AGP_PCI);
}

static void u3_agp_host_init(Object *obj)
{
    U3AGPHostState *s = U3_AGP_HOST(obj);
    PCIHostState *h = PCI_HOST_BRIDGE(obj);
    MemoryRegion *sysmem = get_system_memory();

    memory_region_init_io(&h->conf_mem, obj, &pci_host_conf_le_ops, obj,
                          "u3-agp-conf-idx", 0x1000);
    memory_region_init_io(&h->data_mem, obj, &unin_data_ops, obj,
                          "u3-agp-conf-data", 0x1000);
    memory_region_init(&s->pci_mmio, obj, "u3-agp-mmio", 4 * GiB);
    memory_region_init_io(&s->pci_io, obj, &unassigned_io_ops, obj,
                          "u3-agp-io", 8 * MiB);
    memory_region_init_alias(&s->pci_hole[0], obj, "u3-agp-hole", &s->pci_mmio,
                             0x90000000, 256 * MiB);
    memory_region_init_alias(&s->pci_hole[1], obj, "u3-agp-hole2",
                             &s->pci_mmio, 0xf1000000, 16 * MiB);

    memory_region_add_subregion(sysmem, 0x90000000, &s->pci_hole[0]);
    memory_region_add_subregion(sysmem, 0xf0000000, &s->pci_io);
    memory_region_add_subregion(sysmem, 0xf0800000, &h->conf_mem);
    memory_region_add_subregion(sysmem, 0xf0c00000, &h->data_mem);
    memory_region_add_subregion(sysmem, 0xf1000000, &s->pci_hole[1]);

    qdev_init_gpio_out(DEVICE(obj), s->irqs, ARRAY_SIZE(s->irqs));
}

static void u3_agp_host_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = u3_agp_host_realize;
    dc->user_creatable = false;
}

/* HyperTransport */

#define TYPE_U3_HT_PCI "u3-ht"
#define TYPE_K2_PCI_BRIDGE "k2-pci-bridge"
OBJECT_DECLARE_SIMPLE_TYPE(K2PCIBridge, K2_PCI_BRIDGE)

struct K2PCIBridge {
    PCIBridge parent_obj;

    uint32_t number;            /* U3_K2_MACIO and so on */
};

#define U3_HT_FIRST_K2_SLOT     3

/* Memory that goes to HyperTransport, and the register that says so */
static const struct {
    hwaddr base;
    uint64_t size;
} u3_ht_holes[] = {
    { 0x80000000, 256 * MiB },
    { 0xa0000000, 0x50000000 },
    { 0xfa000000, 80 * MiB },
};

#define U3_HT_DECODE            0x003f00be

/* Inputs of the K2's interrupt controller for the devices behind its bridges */
static const struct {
    int bridge;
    int slot;
    int irq;
} k2_irqs[] = {
    { U3_K2_MACIO, 8, 0x1b },   /* USB */
    { U3_K2_MACIO, 9, 0x1c },
    { U3_K2_SLOT, 11, 0x3f },
    { U3_K2_ATA, 13, 0x27 },
    { U3_K2_ATA, 14, 0x28 },    /* FireWire */
    { U3_K2_GMAC, 15, 0x29 },
    { U3_K2_SATA, 12, 0x00 },
};

/* An interrupt of the root bus is an input of the controller */
static int u3_ht_map_irq(PCIDevice *d, int pin)
{
    return pin;
}

static int k2_bridge_map_irq(PCIDevice *d, int pin)
{
    PCIBus *bus = pci_get_bus(d);
    K2PCIBridge *br = K2_PCI_BRIDGE(pci_bridge_get_device(bus));

    for (int i = 0; i < ARRAY_SIZE(k2_irqs); i++) {
        if (k2_irqs[i].bridge == br->number &&
            k2_irqs[i].slot == PCI_SLOT(d->devfn)) {
            return k2_irqs[i].irq;
        }
    }
    /* This input is not connected in a PowerMac7,3 */
    return U3_NUM_IRQS - 2;
}

static void u3_ht_set_irq(void *opaque, int n, int level)
{
    qemu_set_irq(U3_HT_HOST(opaque)->irqs[n], level);
}

/*
 * The configuration window: devfn << 8 | register for the root bus, and the
 * same with the number of the bus in bits 16 to 23 for others, 16 MiB higher
 */
static uint32_t u3_ht_config_addr(hwaddr addr)
{
    return addr & (addr & 0x01000000 ? 0x00ffffff : 0x0000ffff);
}

static uint64_t u3_ht_config_read(void *opaque, hwaddr addr, unsigned size)
{
    return pci_data_read(PCI_HOST_BRIDGE(opaque)->bus, u3_ht_config_addr(addr),
                         size);
}

static void u3_ht_config_write(void *opaque, hwaddr addr, uint64_t val,
                               unsigned size)
{
    pci_data_write(PCI_HOST_BRIDGE(opaque)->bus, u3_ht_config_addr(addr), val,
                   size);
}

static const MemoryRegionOps u3_ht_config_ops = {
    .read = u3_ht_config_read,
    .write = u3_ht_config_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

/* The configuration space of the host, each register of 32 bits in 16 bytes */
static uint64_t u3_ht_self_read(void *opaque, hwaddr addr, unsigned size)
{
    return pci_host_config_read_common(opaque, addr >> 2, PCI_CONFIG_SPACE_SIZE,
                                       size);
}

static void u3_ht_self_write(void *opaque, hwaddr addr, uint64_t val,
                             unsigned size)
{
    pci_host_config_write_common(opaque, addr >> 2, PCI_CONFIG_SPACE_SIZE, val,
                                 size);
}

static const MemoryRegionOps u3_ht_self_ops = {
    .read = u3_ht_self_read,
    .write = u3_ht_self_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static void u3_ht_host_realize(DeviceState *dev, Error **errp)
{
    U3HTHostState *s = U3_HT_HOST(dev);
    PCIHostState *h = PCI_HOST_BRIDGE(dev);
    PCIDevice *d;

    h->bus = pci_register_root_bus(dev, NULL, u3_ht_set_irq, u3_ht_map_irq, s,
                                   &s->pci_mmio, &s->pci_io, PCI_DEVFN(0, 0),
                                   ARRAY_SIZE(s->irqs), TYPE_PCI_BUS);

    d = pci_create_simple(h->bus, PCI_DEVFN(0, 0), TYPE_U3_HT_PCI);
    memory_region_init_io(&s->self, OBJECT(s), &u3_ht_self_ops, d, "u3-ht-self",
                          0x1000);
    memory_region_add_subregion(get_system_memory(), U3_HT_SELF_BASE, &s->self);

    for (int i = 0; i < U3_NUM_K2_BRIDGES; i++) {
        g_autofree char *name = g_strdup_printf("k2-pci.%d", i);

        d = pci_new(PCI_DEVFN(U3_HT_FIRST_K2_SLOT + i, 0), TYPE_K2_PCI_BRIDGE);
        qdev_prop_set_uint32(DEVICE(d), "number", i);
        s->k2[i] = PCI_BRIDGE(d);
        pci_bridge_map_irq(s->k2[i], name, k2_bridge_map_irq);
        if (!pci_realize_and_unref(d, h->bus, errp)) {
            return;
        }
    }
}

static void u3_ht_host_init(Object *obj)
{
    U3HTHostState *s = U3_HT_HOST(obj);
    MemoryRegion *sysmem = get_system_memory();

    memory_region_init_io(&s->cfg, obj, &u3_ht_config_ops, obj, "u3-ht-cfg",
                          32 * MiB);
    memory_region_init(&s->pci_mmio, obj, "u3-ht-mmio", 4 * GiB);
    memory_region_init_io(&s->pci_io, obj, &unassigned_io_ops, obj, "u3-ht-io",
                          4 * MiB);
    memory_region_add_subregion(sysmem, 0xf2000000, &s->cfg);
    memory_region_add_subregion(sysmem, 0xf4000000, &s->pci_io);

    QEMU_BUILD_BUG_ON(ARRAY_SIZE(s->pci_hole) != ARRAY_SIZE(u3_ht_holes));
    for (int i = 0; i < ARRAY_SIZE(u3_ht_holes); i++) {
        memory_region_init_alias(&s->pci_hole[i], obj, "u3-ht-hole",
                                 &s->pci_mmio, u3_ht_holes[i].base,
                                 u3_ht_holes[i].size);
        memory_region_add_subregion(sysmem, u3_ht_holes[i].base,
                                    &s->pci_hole[i]);
    }

    qdev_init_gpio_out(DEVICE(obj), s->irqs, ARRAY_SIZE(s->irqs));
}

static void u3_ht_host_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = u3_ht_host_realize;
    dc->fw_name = "ht";
    dc->user_creatable = false;
}

static void u3_ht_pci_realize(PCIDevice *d, Error **errp)
{
    pci_set_long(d->config + 0x80, U3_HT_DECODE);
    pci_set_long(d->wmask + 0x80, 0);
}

static void u3_ht_pci_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(oc);

    k->realize = u3_ht_pci_realize;
    k->vendor_id = PCI_VENDOR_ID_APPLE;
    k->device_id = PCI_DEVICE_ID_APPLE_U3_HT;
    k->class_id = PCI_CLASS_BRIDGE_HOST;
    dc->vmsd = &vmstate_pci_device;
    dc->user_creatable = false;
}

static void k2_pci_bridge_realize(PCIDevice *d, Error **errp)
{
    pci_bridge_initfn(d, TYPE_PCI_BUS);
    pci_config_set_device_id(d->config, PCI_DEVICE_ID_APPLE_K2_PCI +
                                        K2_PCI_BRIDGE(d)->number);
}

static const Property k2_pci_bridge_properties[] = {
    DEFINE_PROP_UINT32("number", K2PCIBridge, number, 0),
};

static void k2_pci_bridge_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(oc);

    k->realize = k2_pci_bridge_realize;
    k->exit = pci_bridge_exitfn;
    k->config_write = pci_bridge_write_config;
    k->vendor_id = PCI_VENDOR_ID_APPLE;
    k->device_id = PCI_DEVICE_ID_APPLE_K2_PCI;
    dc->vmsd = &vmstate_pci_device;
    dc->user_creatable = false;
    device_class_set_legacy_reset(dc, pci_bridge_reset);
    device_class_set_props(dc, k2_pci_bridge_properties);
    set_bit(DEVICE_CATEGORY_BRIDGE, dc->categories);
}

/* The whole chip */

static uint64_t u3_regs_read(void *opaque, hwaddr addr, unsigned size)
{
    return addr ? 0 : U3_VERSION;
}

static void u3_regs_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
    qemu_log_mask(LOG_UNIMP, "u3: write 0x%" PRIx64 " to register 0x%"
                  HWADDR_PRIx "\n", val, addr);
}

static const MemoryRegionOps u3_regs_ops = {
    .read = u3_regs_read,
    .write = u3_regs_write,
    .endianness = DEVICE_BIG_ENDIAN,
};

static void u3_set_irq(void *opaque, int n, int level)
{
    qemu_set_irq(U3(opaque)->irqs[n], level);
}

static void u3_realize(DeviceState *dev, Error **errp)
{
    U3State *s = U3(dev);
    MemoryRegion *sysmem = get_system_memory();
    SysBusDevice *sbd;

    if (!sysbus_realize(SYS_BUS_DEVICE(&s->dart), errp)) {
        return;
    }
    sysbus_mmio_map(SYS_BUS_DEVICE(&s->dart), 0, U3_DART_BASE);

    /* The first bus is the default one for cards */
    if (!sysbus_realize(SYS_BUS_DEVICE(&s->agp), errp) ||
        !sysbus_realize(SYS_BUS_DEVICE(&s->ht), errp)) {
        return;
    }
    pci_setup_iommu(PCI_HOST_BRIDGE(&s->agp)->bus, &u3_dart_iommu_ops,
                    &s->dart);
    pci_setup_iommu(PCI_HOST_BRIDGE(&s->ht)->bus, &u3_dart_iommu_ops, &s->dart);

    qdev_prop_set_uint32(DEVICE(&s->pic), "model", OPENPIC_MODEL_KEYLARGO);
    qdev_prop_set_bit(DEVICE(&s->pic), "big-endian", true);
    sbd = SYS_BUS_DEVICE(&s->pic);
    if (!sysbus_realize(sbd, errp)) {
        return;
    }
    /* The registers of the HyperTransport host are in its window */
    memory_region_add_subregion_overlap(sysmem, U3_PIC_BASE,
                                        sysbus_mmio_get_region(sbd, 0), -1);
    memory_region_add_subregion(sysmem, U3_REGS_BASE, &s->regs);

    qdev_init_gpio_in(dev, u3_set_irq, U3_NUM_IRQS);
    sysbus_connect_irq(sbd, OPENPIC_OUTPUT_INT,
                       qdev_get_gpio_in(dev, U3_PIC_IRQ));
    qdev_connect_gpio_out(DEVICE(&s->agp), 4,
                          qdev_get_gpio_in(dev, U3_AGP_SLOT_IRQ));
    for (int i = 0; i < U3_NUM_IRQS; i++) {
        qdev_connect_gpio_out(DEVICE(&s->ht), i, qdev_get_gpio_in(dev, i));
    }
    for (int i = 0; i < ARRAY_SIZE(s->shared_irqs); i++) {
        DeviceState *or = DEVICE(&s->shared_irqs[i]);
        int irq = U3_AGP_SWIZZLED_IRQ + i;

        qdev_prop_set_uint16(or, "num-lines", 2);
        if (!qdev_realize(or, NULL, errp)) {
            return;
        }
        qdev_connect_gpio_out(DEVICE(&s->agp), i, qdev_get_gpio_in(or, 0));
        qdev_connect_gpio_out(DEVICE(&s->ht), irq, qdev_get_gpio_in(or, 1));
        qdev_connect_gpio_out(or, 0, qdev_get_gpio_in(dev, irq));
    }
}

static void u3_init(Object *obj)
{
    U3State *s = U3(obj);

    memory_region_init_io(&s->regs, obj, &u3_regs_ops, s, "u3", 0x1000);
    object_initialize_child(obj, "dart", &s->dart, TYPE_U3_DART);
    object_initialize_child(obj, "agp", &s->agp, TYPE_U3_AGP_HOST);
    object_initialize_child(obj, "ht", &s->ht, TYPE_U3_HT_HOST);
    object_initialize_child(obj, "pic", &s->pic, TYPE_OPENPIC);
    for (int i = 0; i < ARRAY_SIZE(s->shared_irqs); i++) {
        object_initialize_child(obj, "shared-irq[*]", &s->shared_irqs[i],
                                TYPE_OR_IRQ);
    }
    qdev_init_gpio_out(DEVICE(obj), s->irqs, U3_NUM_IRQS);
}

static void u3_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = u3_realize;
    dc->desc = "Apple U3 memory controller and host bridge";
    dc->user_creatable = false;
}

static const TypeInfo u3_types[] = {
    {
        .name = TYPE_U3_DART,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(U3DARTState),
        .instance_init = u3_dart_init,
        .class_init = u3_dart_class_init,
    }, {
        .name = TYPE_U3_DART_IOMMU,
        .parent = TYPE_IOMMU_MEMORY_REGION,
        .class_init = u3_dart_iommu_class_init,
    }, {
        .name = TYPE_U3_AGP_PCI,
        .parent = TYPE_PCI_DEVICE,
        .instance_size = sizeof(U3AGPPCIState),
        .class_init = u3_agp_pci_class_init,
        .interfaces = (const InterfaceInfo[]) {
            { INTERFACE_CONVENTIONAL_PCI_DEVICE },
            { TYPE_AGP_BRIDGE },
            { },
        },
    }, {
        .name = TYPE_U3_AGP_HOST,
        .parent = TYPE_PCI_HOST_BRIDGE,
        .instance_size = sizeof(U3AGPHostState),
        .instance_init = u3_agp_host_init,
        .class_init = u3_agp_host_class_init,
    }, {
        .name = TYPE_U3_HT_PCI,
        .parent = TYPE_PCI_DEVICE,
        .instance_size = sizeof(PCIDevice),
        .class_init = u3_ht_pci_class_init,
        .interfaces = (const InterfaceInfo[]) {
            { INTERFACE_CONVENTIONAL_PCI_DEVICE },
            { },
        },
    }, {
        .name = TYPE_K2_PCI_BRIDGE,
        .parent = TYPE_PCI_BRIDGE,
        .instance_size = sizeof(K2PCIBridge),
        .class_init = k2_pci_bridge_class_init,
        .interfaces = (const InterfaceInfo[]) {
            { INTERFACE_CONVENTIONAL_PCI_DEVICE },
            { },
        },
    }, {
        .name = TYPE_U3_HT_HOST,
        .parent = TYPE_PCI_HOST_BRIDGE,
        .instance_size = sizeof(U3HTHostState),
        .instance_init = u3_ht_host_init,
        .class_init = u3_ht_host_class_init,
    }, {
        .name = TYPE_U3,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(U3State),
        .instance_init = u3_init,
        .class_init = u3_class_init,
    },
};

DEFINE_TYPES(u3_types)
