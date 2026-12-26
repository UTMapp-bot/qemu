/*
 * QEMU PCI VGA Emulator.
 *
 * see docs/specs/standard-vga.rst for virtual hardware specs.
 *
 * Copyright (c) 2003 Fabrice Bellard
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#include "qemu/osdep.h"
#include "hw/pci/pci_device.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "vga_int.h"
#include "ui/pixel_ops.h"
#include "ui/console.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/core/loader.h"
#include "hw/display/edid.h"
#include "qom/object.h"
#include "hw/acpi/acpi_aml_interface.h"
#include "hw/nvram/fw_cfg.h"
#include "qemu/bswap.h"
#include "qemu/datadir.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/target-info.h"
#include "system/system.h"
#include "trace.h"

enum vga_pci_flags {
    PCI_VGA_FLAG_ENABLE_MMIO = 1,
    PCI_VGA_FLAG_ENABLE_QEXT = 2,
    PCI_VGA_FLAG_ENABLE_EDID = 3,
    PCI_VGA_FLAG_ENABLE_MAC_ACCEL = 4,
};

/*
 * PVMAC: a hardware cursor for the video driver of Mac OS 9, see
 * docs/specs/standard-vga.rst. The guest puts its image into the last 16 KiB
 * of the VRAM.
 */
#define PVMAC_OFFSET            0x800
#define PVMAC_SIZE              0x800
#define PVMAC_ID_VALUE          0x50564d43  /* 'PVMC' */
#define PVMAC_VERSION_VALUE     1
#define PVMAC_CAP_HWCURSOR      (1u << 0)
#define PVMAC_CURSOR_SLOT_SIZE  (64 * 64 * 4)
#define PVMAC_NDRV_FILENAME     "qemu_vga_accel.ndrv"

enum {
    PVMAC_REG_ID         = 0x00,
    PVMAC_REG_VERSION    = 0x04,
    PVMAC_REG_CAPS       = 0x08,
    PVMAC_REG_STATUS     = 0x0c,
    PVMAC_REG_CUR_CTRL   = 0x10,
    PVMAC_REG_CUR_POS    = 0x14,
    PVMAC_REG_CUR_HOT    = 0x18,
    PVMAC_REG_CUR_SIZE   = 0x1c,
    PVMAC_REG_CUR_DEFINE = 0x20,
    PVMAC_REG_CUR_OFFSET = 0x24,
};

#define PVMAC_CUR_CTRL_VISIBLE  (1u << 0)
#define PVMAC_STATUS_ERROR      (1u << 1)
#define PVMAC_ERR_BAD_SIZE      1
#define PVMAC_ERR_BAD_HOTSPOT   2

typedef struct PVMACState {
    uint32_t status;
    uint32_t cur_ctrl;
    uint32_t cur_pos;
    uint32_t cur_hot;
    uint32_t cur_size;
    /* of the cursor that is shown: the registers can have the next one's */
    uint32_t image_hot;
    uint32_t image_size;        /* 0 without a cursor */
} PVMACState;

struct PCIVGAState {
    PCIDevice dev;
    VGACommonState vga;
    uint32_t flags;
    qemu_edid_info edid_info;
    MemoryRegion mmio;
    MemoryRegion mrs[5];
    uint8_t edid[384];
    PVMACState pvmac;
    Notifier machine_done;
};

#define TYPE_PCI_VGA "pci-vga"
OBJECT_DECLARE_SIMPLE_TYPE(PCIVGAState, PCI_VGA)

static bool has_mac_accel(PCIVGAState *d)
{
    return d->flags & (1 << PCI_VGA_FLAG_ENABLE_MAC_ACCEL);
}

static uint32_t pvmac_cursor_offset(PCIVGAState *d)
{
    /* There is at least 1 MiB */
    return d->vga.vram_size - PVMAC_CURSOR_SLOT_SIZE;
}

static void pvmac_mouse_set(PCIVGAState *d)
{
    /* The guest says where the hotspot is, the displays want the corner */
    int x = (int16_t)d->pvmac.cur_pos - (int)(d->pvmac.image_hot & 0xffff);
    int y = (int16_t)(d->pvmac.cur_pos >> 16) - (int)(d->pvmac.image_hot >> 16);
    bool visible = d->pvmac.image_size &&
                   (d->pvmac.cur_ctrl & PVMAC_CUR_CTRL_VISIBLE);

    trace_vga_pvmac_cursor_pos(x, y, visible);
    qemu_console_set_mouse(d->vga.con, x, y, visible);
}

/* The image has pixels of A, R, G and B in this order of bytes */
static bool pvmac_cursor_define(PCIVGAState *d, uint32_t size, uint32_t hot)
{
    uint32_t hot_x = hot & 0xffff, hot_y = hot >> 16;
    const uint8_t *src = d->vga.vram_ptr + pvmac_cursor_offset(d);
    uint32_t error = 0;
    QEMUCursor *c;

    if (size != 32 && size != 64) {
        error = PVMAC_ERR_BAD_SIZE;
    } else if (hot_x >= size || hot_y >= size) {
        error = PVMAC_ERR_BAD_HOTSPOT;
    }
    if (error) {
        qemu_log_mask(LOG_GUEST_ERROR, "vga: bad cursor, size %u, hotspot "
                      "%u,%u\n", size, hot_x, hot_y);
        d->pvmac.status = PVMAC_STATUS_ERROR | error << 8;
        return false;
    }

    trace_vga_pvmac_cursor_define(size, hot_x, hot_y);
    c = cursor_alloc(size, size);
    c->hot_x = hot_x;
    c->hot_y = hot_y;
    for (uint32_t i = 0; i < size * size; i++) {
        c->data[i] = ldl_be_p(src + i * 4);
    }
    qemu_console_set_cursor(d->vga.con, c);
    cursor_unref(c);
    d->pvmac.image_size = size;
    d->pvmac.image_hot = hot;
    d->pvmac.status = 0;
    pvmac_mouse_set(d);
    return true;
}

static bool mac_accel_exists(void *opaque, int version_id)
{
    return has_mac_accel(opaque);
}

static int vga_pci_post_load(void *opaque, int version_id)
{
    PCIVGAState *d = opaque;
    uint32_t status = d->pvmac.status;

    if (!has_mac_accel(d)) {
        return 0;
    }
    if (!d->pvmac.image_size) {
        pvmac_mouse_set(d);
    } else if (!pvmac_cursor_define(d, d->pvmac.image_size,
                                    d->pvmac.image_hot)) {
        return -EINVAL;
    }
    d->pvmac.status = status;
    return 0;
}

static const VMStateDescription vmstate_pvmac = {
    .name = "vga-mac-accel",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(status, PVMACState),
        VMSTATE_UINT32(cur_ctrl, PVMACState),
        VMSTATE_UINT32(cur_pos, PVMACState),
        VMSTATE_UINT32(cur_hot, PVMACState),
        VMSTATE_UINT32(cur_size, PVMACState),
        VMSTATE_UINT32(image_hot, PVMACState),
        VMSTATE_UINT32(image_size, PVMACState),
        VMSTATE_END_OF_LIST()
    }
};

/*
 * A subsection of this would be taken for one of vmstate_vga_common, which has
 * the same name.
 */
static const VMStateDescription vmstate_vga_pci = {
    .name = "vga",
    .version_id = 2,
    .minimum_version_id = 2,
    .post_load = vga_pci_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(dev, PCIVGAState),
        VMSTATE_STRUCT(vga, PCIVGAState, 0, vmstate_vga_common, VGACommonState),
        VMSTATE_STRUCT_TEST(pvmac, PCIVGAState, mac_accel_exists, 1,
                            vmstate_pvmac, PVMACState),
        VMSTATE_END_OF_LIST()
    }
};

static uint64_t pci_vga_ioport_read(void *ptr, hwaddr addr,
                                    unsigned size)
{
    VGACommonState *s = ptr;
    uint64_t ret = 0;

    switch (size) {
    case 1:
        ret = vga_ioport_read(s, addr + 0x3c0);
        break;
    case 2:
        ret  = vga_ioport_read(s, addr + 0x3c0);
        ret |= vga_ioport_read(s, addr + 0x3c1) << 8;
        break;
    }
    return ret;
}

static void pci_vga_ioport_write(void *ptr, hwaddr addr,
                                 uint64_t val, unsigned size)
{
    VGACommonState *s = ptr;

    switch (size) {
    case 1:
        vga_ioport_write(s, addr + 0x3c0, val);
        break;
    case 2:
        /*
         * Update bytes in little endian order.  Allows to update
         * indexed registers with a single word write because the
         * index byte is updated first.
         */
        vga_ioport_write(s, addr + 0x3c0, val & 0xff);
        vga_ioport_write(s, addr + 0x3c1, (val >> 8) & 0xff);
        break;
    }
}

static const MemoryRegionOps pci_vga_ioport_ops = {
    .read = pci_vga_ioport_read,
    .write = pci_vga_ioport_write,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 2,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static uint64_t pci_vga_bochs_read(void *ptr, hwaddr addr,
                                   unsigned size)
{
    VGACommonState *s = ptr;
    int index = addr >> 1;

    vbe_ioport_write_index(s, 0, index);
    return vbe_ioport_read_data(s, 0);
}

static void pci_vga_bochs_write(void *ptr, hwaddr addr,
                                uint64_t val, unsigned size)
{
    VGACommonState *s = ptr;
    int index = addr >> 1;

    vbe_ioport_write_index(s, 0, index);
    vbe_ioport_write_data(s, 0, val);
}

static const MemoryRegionOps pci_vga_bochs_ops = {
    .read = pci_vga_bochs_read,
    .write = pci_vga_bochs_write,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 2,
    .impl.max_access_size = 2,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static uint64_t pci_vga_qext_read(void *ptr, hwaddr addr, unsigned size)
{
    VGACommonState *s = ptr;

    switch (addr) {
    case PCI_VGA_QEXT_REG_SIZE:
        return PCI_VGA_QEXT_SIZE;
    case PCI_VGA_QEXT_REG_BYTEORDER:
        return s->big_endian_fb ?
            PCI_VGA_QEXT_BIG_ENDIAN : PCI_VGA_QEXT_LITTLE_ENDIAN;
    default:
        return 0;
    }
}

static void pci_vga_qext_write(void *ptr, hwaddr addr,
                               uint64_t val, unsigned size)
{
    VGACommonState *s = ptr;

    switch (addr) {
    case PCI_VGA_QEXT_REG_BYTEORDER:
        if (val == PCI_VGA_QEXT_BIG_ENDIAN) {
            s->big_endian_fb = true;
        }
        if (val == PCI_VGA_QEXT_LITTLE_ENDIAN) {
            s->big_endian_fb = false;
        }
        break;
    }
}

static bool vga_get_big_endian_fb(Object *obj, Error **errp)
{
    PCIVGAState *d = PCI_VGA(PCI_DEVICE(obj));

    return d->vga.big_endian_fb;
}

static void vga_set_big_endian_fb(Object *obj, bool value, Error **errp)
{
    PCIVGAState *d = PCI_VGA(PCI_DEVICE(obj));

    d->vga.big_endian_fb = value;
}

static const MemoryRegionOps pci_vga_qext_ops = {
    .read = pci_vga_qext_read,
    .write = pci_vga_qext_write,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static uint64_t pvmac_read(void *opaque, hwaddr addr, unsigned size)
{
    PCIVGAState *d = opaque;

    switch (addr) {
    case PVMAC_REG_ID:
        return PVMAC_ID_VALUE;
    case PVMAC_REG_VERSION:
        return PVMAC_VERSION_VALUE;
    case PVMAC_REG_CAPS:
        return PVMAC_CAP_HWCURSOR;
    case PVMAC_REG_STATUS:
        return d->pvmac.status;
    case PVMAC_REG_CUR_CTRL:
        return d->pvmac.cur_ctrl;
    case PVMAC_REG_CUR_POS:
        return d->pvmac.cur_pos;
    case PVMAC_REG_CUR_HOT:
        return d->pvmac.cur_hot;
    case PVMAC_REG_CUR_SIZE:
        return d->pvmac.cur_size;
    case PVMAC_REG_CUR_OFFSET:
        return pvmac_cursor_offset(d);
    default:
        return 0;
    }
}

static void pvmac_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    PCIVGAState *d = opaque;

    switch (addr) {
    case PVMAC_REG_CUR_CTRL:
        val &= PVMAC_CUR_CTRL_VISIBLE;
        if (val != d->pvmac.cur_ctrl) {
            d->pvmac.cur_ctrl = val;
            pvmac_mouse_set(d);
        }
        break;
    case PVMAC_REG_CUR_POS:
        if (val != d->pvmac.cur_pos) {
            d->pvmac.cur_pos = val;
            pvmac_mouse_set(d);
        }
        break;
    case PVMAC_REG_CUR_HOT:
        d->pvmac.cur_hot = val;
        break;
    case PVMAC_REG_CUR_SIZE:
        d->pvmac.cur_size = val;
        break;
    case PVMAC_REG_CUR_DEFINE:
        pvmac_cursor_define(d, d->pvmac.cur_size, d->pvmac.cur_hot);
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "vga: write to mac-accel register 0x%"
                      HWADDR_PRIx "\n", addr);
        break;
    }
}

static const MemoryRegionOps pvmac_ops = {
    .read = pvmac_read,
    .write = pvmac_write,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

/* Give Mac OS the driver that knows the cursor, not the one of the machine */
static void pvmac_machine_done(Notifier *notifier, void *data)
{
    FWCfgState *fw_cfg = fw_cfg_find();
    g_autofree char *path = NULL;
    g_autoptr(GError) err = NULL;
    char *ndrv;
    size_t size;

    if (!target_base_ppc() || !fw_cfg) {
        return;
    }
    path = qemu_find_file(QEMU_FILE_TYPE_BIOS, PVMAC_NDRV_FILENAME);
    if (!path) {
        warn_report("vga: %s not found, no hardware cursor for Mac OS 9",
                    PVMAC_NDRV_FILENAME);
    } else if (!g_file_get_contents(path, &ndrv, &size, &err)) {
        warn_report("vga: %s", err->message);
    } else {
        g_free(fw_cfg_modify_file(fw_cfg, "ndrv/qemu_vga.ndrv", ndrv, size));
    }
}

void pci_std_vga_mmio_region_init(VGACommonState *s,
                                  Object *owner,
                                  MemoryRegion *parent,
                                  MemoryRegion *subs,
                                  bool qext, bool edid)
{
    PCIVGAState *d = container_of(s, PCIVGAState, vga);

    memory_region_init_io(&subs[0], owner, &pci_vga_ioport_ops, s,
                          "vga ioports remapped", PCI_VGA_IOPORT_SIZE);
    memory_region_add_subregion(parent, PCI_VGA_IOPORT_OFFSET,
                                &subs[0]);

    memory_region_init_io(&subs[1], owner, &pci_vga_bochs_ops, s,
                          "bochs dispi interface", PCI_VGA_BOCHS_SIZE);
    memory_region_add_subregion(parent, PCI_VGA_BOCHS_OFFSET,
                                &subs[1]);

    if (qext) {
        memory_region_init_io(&subs[2], owner, &pci_vga_qext_ops, s,
                              "qemu extended regs", PCI_VGA_QEXT_SIZE);
        memory_region_add_subregion(parent, PCI_VGA_QEXT_OFFSET,
                                    &subs[2]);
    }

    if (edid) {
        qemu_edid_generate(d->edid, sizeof(d->edid), &d->edid_info);
        qemu_edid_region_io(&subs[3], owner, d->edid, sizeof(d->edid));
        memory_region_add_subregion(parent, 0, &subs[3]);
    }
}

static void pci_std_vga_realize(PCIDevice *dev, Error **errp)
{
    PCIVGAState *d = PCI_VGA(dev);
    VGACommonState *s = &d->vga;
    bool qext = false;
    bool edid = false;

    if (has_mac_accel(d) && !(d->flags & (1 << PCI_VGA_FLAG_ENABLE_MMIO))) {
        error_setg(errp, "mac-accel=on needs mmio=on");
        return;
    }

    /* vga + console init */
    if (!vga_common_init(s, OBJECT(dev), errp)) {
        return;
    }
    vga_init(s, OBJECT(dev), pci_address_space(dev), pci_address_space_io(dev),
             true);

    s->con = qemu_graphic_console_create(DEVICE(dev), 0, s->hw_ops, s);

    /* XXX: VGA_RAM_SIZE must be a power of two */
    pci_register_bar(&d->dev, 0, PCI_BASE_ADDRESS_MEM_PREFETCH, &s->vram);

    /* mmio bar for vga register access */
    if (d->flags & (1 << PCI_VGA_FLAG_ENABLE_MMIO)) {
        memory_region_init_io(&d->mmio, OBJECT(dev), &unassigned_io_ops, NULL,
                              "vga.mmio", PCI_VGA_MMIO_SIZE);

        if (d->flags & (1 << PCI_VGA_FLAG_ENABLE_QEXT)) {
            qext = true;
            pci_set_byte(&d->dev.config[PCI_REVISION_ID], 2);
        }
        if (d->flags & (1 << PCI_VGA_FLAG_ENABLE_EDID)) {
            edid = true;
        }
        pci_std_vga_mmio_region_init(s, OBJECT(dev), &d->mmio, d->mrs,
                                     qext, edid);
        if (has_mac_accel(d)) {
            memory_region_init_io(&d->mrs[4], OBJECT(dev), &pvmac_ops, d,
                                  "mac-accel regs", PVMAC_SIZE);
            memory_region_add_subregion(&d->mmio, PVMAC_OFFSET, &d->mrs[4]);
            d->machine_done.notify = pvmac_machine_done;
            qemu_add_machine_init_done_notifier(&d->machine_done);
        }

        pci_register_bar(&d->dev, 2, PCI_BASE_ADDRESS_SPACE_MEMORY, &d->mmio);
    }
}

static void pci_std_vga_reset(DeviceState *dev)
{
    PCIVGAState *d = PCI_VGA(dev);

    if (has_mac_accel(d)) {
        memset(&d->pvmac, 0, sizeof(d->pvmac));
        pvmac_mouse_set(d);
    }
}

static void pci_secondary_vga_realize(PCIDevice *dev, Error **errp)
{
    PCIVGAState *d = PCI_VGA(dev);
    VGACommonState *s = &d->vga;
    bool qext = false;
    bool edid = false;

    /* vga + console init */
    if (!vga_common_init(s, OBJECT(dev), errp)) {
        return;
    }
    s->con = qemu_graphic_console_create(DEVICE(dev), 0, s->hw_ops, s);

    /* mmio bar */
    memory_region_init_io(&d->mmio, OBJECT(dev), &unassigned_io_ops, NULL,
                          "vga.mmio", PCI_VGA_MMIO_SIZE);

    if (d->flags & (1 << PCI_VGA_FLAG_ENABLE_QEXT)) {
        qext = true;
        pci_set_byte(&d->dev.config[PCI_REVISION_ID], 2);
    }
    if (d->flags & (1 << PCI_VGA_FLAG_ENABLE_EDID)) {
        edid = true;
    }
    pci_std_vga_mmio_region_init(s, OBJECT(dev), &d->mmio, d->mrs, qext, edid);

    pci_register_bar(&d->dev, 0, PCI_BASE_ADDRESS_MEM_PREFETCH, &s->vram);
    pci_register_bar(&d->dev, 2, PCI_BASE_ADDRESS_SPACE_MEMORY, &d->mmio);
}

static void pci_secondary_vga_exit(PCIDevice *dev)
{
    PCIVGAState *d = PCI_VGA(dev);
    VGACommonState *s = &d->vga;

    qemu_graphic_console_close(s->con);
    memory_region_del_subregion(&d->mmio, &d->mrs[0]);
    memory_region_del_subregion(&d->mmio, &d->mrs[1]);
    if (d->flags & (1 << PCI_VGA_FLAG_ENABLE_QEXT)) {
        memory_region_del_subregion(&d->mmio, &d->mrs[2]);
    }
    if (d->flags & (1 << PCI_VGA_FLAG_ENABLE_EDID)) {
        memory_region_del_subregion(&d->mmio, &d->mrs[3]);
    }
}

static void pci_secondary_vga_init(Object *obj)
{
    /* Expose framebuffer byteorder via QOM */
    object_property_add_bool(obj, "big-endian-framebuffer",
                             vga_get_big_endian_fb, vga_set_big_endian_fb);
}

static void pci_secondary_vga_reset(DeviceState *dev)
{
    PCIVGAState *d = PCI_VGA(PCI_DEVICE(dev));
    vga_common_reset(&d->vga);
}

static const Property vga_pci_properties[] = {
    DEFINE_PROP_UINT32("vgamem_mb", PCIVGAState, vga.vram_size_mb, 16),
    DEFINE_PROP_BIT("mmio", PCIVGAState, flags, PCI_VGA_FLAG_ENABLE_MMIO, true),
    DEFINE_PROP_BIT("mac-accel",
                    PCIVGAState, flags, PCI_VGA_FLAG_ENABLE_MAC_ACCEL, false),
    DEFINE_PROP_BIT("qemu-extended-regs",
                    PCIVGAState, flags, PCI_VGA_FLAG_ENABLE_QEXT, true),
    DEFINE_PROP_BIT("edid",
                    PCIVGAState, flags, PCI_VGA_FLAG_ENABLE_EDID, true),
    DEFINE_EDID_PROPERTIES(PCIVGAState, edid_info),
};

static const Property secondary_pci_properties[] = {
    DEFINE_PROP_UINT32("vgamem_mb", PCIVGAState, vga.vram_size_mb, 16),
    DEFINE_PROP_BIT("qemu-extended-regs",
                    PCIVGAState, flags, PCI_VGA_FLAG_ENABLE_QEXT, true),
    DEFINE_PROP_BIT("edid",
                    PCIVGAState, flags, PCI_VGA_FLAG_ENABLE_EDID, true),
    DEFINE_EDID_PROPERTIES(PCIVGAState, edid_info),
};

static void vga_pci_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);
    AcpiDevAmlIfClass *adevc = ACPI_DEV_AML_IF_CLASS(klass);

    k->vendor_id = PCI_VENDOR_ID_QEMU;
    k->device_id = PCI_DEVICE_ID_QEMU_VGA;
    dc->vmsd = &vmstate_vga_pci;
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
    adevc->build_dev_aml = build_vga_aml;
}

static const TypeInfo vga_pci_type_info = {
    .name = TYPE_PCI_VGA,
    .parent = TYPE_PCI_DEVICE,
    .instance_size = sizeof(PCIVGAState),
    .abstract = true,
    .class_init = vga_pci_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { INTERFACE_CONVENTIONAL_PCI_DEVICE },
        { TYPE_ACPI_DEV_AML_IF },
        { },
    },
};

static void vga_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->realize = pci_std_vga_realize;
    k->romfile = "vgabios-stdvga.bin";
    k->class_id = PCI_CLASS_DISPLAY_VGA;
    device_class_set_props(dc, vga_pci_properties);
    device_class_set_legacy_reset(dc, pci_std_vga_reset);
    dc->hotpluggable = false;

    /* Expose framebuffer byteorder via QOM */
    object_class_property_add_bool(klass, "big-endian-framebuffer",
                                   vga_get_big_endian_fb, vga_set_big_endian_fb);
}

static void secondary_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->realize = pci_secondary_vga_realize;
    k->exit = pci_secondary_vga_exit;
    k->class_id = PCI_CLASS_DISPLAY_OTHER;
    device_class_set_props(dc, secondary_pci_properties);
    device_class_set_legacy_reset(dc, pci_secondary_vga_reset);
}

static const TypeInfo vga_info = {
    .name          = "VGA",
    .parent        = TYPE_PCI_VGA,
    .class_init    = vga_class_init,
    .secure        = true,
};

static const TypeInfo secondary_info = {
    .name          = "secondary-vga",
    .parent        = TYPE_PCI_VGA,
    .instance_init = pci_secondary_vga_init,
    .class_init    = secondary_class_init,
    .secure        = true,
};

static void vga_register_types(void)
{
    type_register_static(&vga_pci_type_info);
    type_register_static(&vga_info);
    type_register_static(&secondary_info);
}

type_init(vga_register_types)
