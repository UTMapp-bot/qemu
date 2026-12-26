/*
 * Apple Power Mac G5 (PowerMac7,3)
 *
 * A PowerPC 970 machine of 2004 with the U3 as host bridge and memory
 * controller and the K2 as I/O chip. The mac99 machine with a 970 CPU has the
 * devices of a G4 instead, which Linux can live with but Mac OS X cannot.
 *
 * It needs firmware of its own, see roms/openbios-g5.
 *
 * Based on the machine by cat7, https://github.com/cat7/qemu, and with parts of
 * mac_newworld.c, which has the notice of its MIT licence:
 * Copyright (c) 2004-2007 Fabrice Bellard
 * Copyright (c) 2007 Jocelyn Mayer
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "cpu.h"
#include "elf.h"
#include "exec/target_page.h"
#include "hw/audio/model.h"
#include "hw/core/boards.h"
#include "hw/core/fw-path-provider.h"
#include "hw/core/irq.h"
#include "hw/core/loader.h"
#include "hw/core/qdev-properties.h"
#include "hw/ide/ide-bus.h"
#include "hw/ide/k2.h"
#include "hw/misc/macio/macio.h"
#include "hw/nvram/fw_cfg.h"
#include "hw/nvram/mac_nvram.h"
#include "hw/pci-host/u3.h"
#include "hw/pci/pci.h"
#include "hw/pci/pci_bus.h"
#include "hw/ppc/ppc.h"
#include "hw/usb/usb.h"
#include "net/net.h"
#include "qapi/error.h"
#include "qemu/datadir.h"
#include "qemu/error-report.h"
#include "qemu/units.h"
#include "system/blockdev.h"
#include "system/reset.h"
#include "system/system.h"

#define TYPE_POWERMAC_G5_MACHINE MACHINE_TYPE_NAME("powermac7_3")

#define PROM_FILENAME       "openbios-ppc-g5"
#define PROM_BASE           0xfff00000
#define PROM_SIZE           (1 * MiB)
#define NVRAM_BASE          0xfff04000
#define FW_CFG_BASE         0xf0000510
#define NDRV_VGA_FILENAME   "qemu_vga.ndrv"

#define KERNEL_LOAD_ADDR    0x01000000
#define KERNEL_GAP          0x00100000

/* RAM up to here is at 0, and the rest is at 4 GiB */
#define LOW_RAM_MAX         (2 * GiB)
/* As much as a PowerMac7,3 takes */
#define RAM_MAX             (8 * GiB)

#define TB_FREQ             (25 * 1000 * 1000)
/* What the guest is told */
#define CPU_FREQ            (2000 * 1000 * 1000u)
#define BUS_FREQ            (1000 * 1000 * 1000u)

/* The firmware's name for a machine that has only a PMU and USB for input */
#define VIA_CONFIG_PMU      1

typedef struct G5BootInfo {
    hwaddr kernel_base, initrd_base, cmdline_base;
    ssize_t kernel_size, initrd_size;
    uint16_t device;
} G5BootInfo;

static void g5_cpu_reset(void *opaque)
{
    PowerPCCPU *cpu = opaque;

    cpu_ppc_tb_reset(&cpu->env);
    cpu_reset(CPU(cpu));
    cpu->env.nip = PROM_BASE + 0x100;
}

/*
 * An OS stops the time base while it copies that of a running CPU to the one it
 * starts. Ours goes on, so the copy is late; make them the same when the guest is
 * done. For the CPUs that run, this is not more than an update of 64 bits.
 */
static void g5_set_timebase_enable(void *opaque, int n, int level)
{
    CPUState *cs;

    if (!level) {
        return;
    }
    CPU_FOREACH(cs) {
        ppc_tb_t *first = cpu_env(first_cpu)->tb_env;
        ppc_tb_t *tb = cpu_env(cs)->tb_env;

        qatomic_set(&tb->tb_offset, first->tb_offset);
        qatomic_set(&tb->atb_offset, first->atb_offset);
    }
}

static void g5_fw_cfg_boot_set(void *opaque, const char *boot_device,
                               Error **errp)
{
    fw_cfg_modify_i16(opaque, FW_CFG_BOOT_DEVICE, boot_device[0]);
}

static uint64_t g5_translate_kernel_address(void *opaque, uint64_t addr)
{
    return (addr & 0x0fffffff) + KERNEL_LOAD_ADDR;
}

/* The first CPU starts, and the others wait for a reset by the first */
static void g5_init_cpus(MachineState *machine, PowerPCCPU **cpus)
{
    for (int i = 0; i < machine->smp.cpus; i++) {
        cpus[i] = POWERPC_CPU(object_new(machine->cpu_type));
        qdev_prop_set_bit(DEVICE(cpus[i]), "start-powered-off", i > 0);
        qdev_realize_and_unref(DEVICE(cpus[i]), NULL, &error_fatal);
        cpu_ppc_tb_init(&cpus[i]->env, TB_FREQ);
        qemu_register_reset(g5_cpu_reset, cpus[i]);
    }
}

static uint64_t g5_init_ram(MachineState *machine)
{
    MemoryRegion *sysmem = get_system_memory();
    uint64_t low_size = MIN(machine->ram_size, LOW_RAM_MAX);
    MemoryRegion *low, *high;

    if (machine->ram_size > RAM_MAX) {
        error_report("this machine has at most 8 GiB of RAM");
        exit(1);
    }
    if (low_size == machine->ram_size) {
        memory_region_add_subregion(sysmem, 0, machine->ram);
        return low_size;
    }
    low = g_new(MemoryRegion, 1);
    high = g_new(MemoryRegion, 1);
    memory_region_init_alias(low, NULL, "ram-low", machine->ram, 0, low_size);
    memory_region_init_alias(high, NULL, "ram-high", machine->ram, low_size,
                             machine->ram_size - low_size);
    memory_region_add_subregion(sysmem, 0, low);
    memory_region_add_subregion(sysmem, 4 * GiB, high);
    return low_size;
}

static void g5_init_firmware(MachineState *machine)
{
    const char *name = machine->firmware ?: PROM_FILENAME;
    g_autofree char *filename = qemu_find_file(QEMU_FILE_TYPE_BIOS, name);
    MemoryRegion *rom = g_new(MemoryRegion, 1);
    ssize_t size = -1;

    memory_region_init_rom(rom, NULL, "powermac.rom", PROM_SIZE, &error_fatal);
    memory_region_add_subregion(get_system_memory(), PROM_BASE, rom);

    if (filename) {
        size = load_elf(filename, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
                        ELFDATA2MSB, PPC_ELF_MACHINE, 0, 0);
    }
    if (size <= 0 || size > PROM_SIZE) {
        error_report("could not load firmware '%s'", name);
        exit(1);
    }
}

static void g5_load_kernel(MachineState *machine, uint64_t ram_size,
                           G5BootInfo *info)
{
    hwaddr end;

    if (!machine->kernel_filename) {
        const char *order = machine->boot_config.order;

        info->device = order[strcspn(order, "cdef")];
        if (!info->device) {
            error_report("no valid boot device for this machine");
            exit(1);
        }
        return;
    }

    info->device = 'm';
    info->kernel_base = KERNEL_LOAD_ADDR;
    info->kernel_size = load_elf(machine->kernel_filename, NULL,
                                 g5_translate_kernel_address, NULL, NULL, NULL,
                                 NULL, NULL, ELFDATA2MSB, PPC_ELF_MACHINE, 0,
                                 0);
    if (info->kernel_size < 0) {
        info->kernel_size = load_image_targphys(machine->kernel_filename,
                                                info->kernel_base,
                                                ram_size - info->kernel_base,
                                                &error_fatal);
    }
    end = TARGET_PAGE_ALIGN(info->kernel_base + info->kernel_size + KERNEL_GAP);
    if (machine->initrd_filename) {
        info->initrd_base = end;
        info->initrd_size = load_image_targphys(machine->initrd_filename,
                                                info->initrd_base,
                                                ram_size - info->initrd_base,
                                                &error_fatal);
        end = TARGET_PAGE_ALIGN(info->initrd_base + info->initrd_size);
    }
    if (machine->kernel_cmdline) {
        info->cmdline_base = end;
        pstrcpy_targphys("cmdline", end, TARGET_PAGE_SIZE,
                         machine->kernel_cmdline);
    }
}

static PCIBus *g5_k2_bus(U3State *u3, int bridge)
{
    return pci_bridge_get_sec_bus(u3->ht.k2[bridge]);
}

static K2MacIOState *g5_init_macio(MachineState *machine, U3State *u3,
                                   PowerPCCPU **cpus)
{
    PCIDevice *d = pci_new(PCI_DEVFN(7, 0), TYPE_K2_MACIO);
    K2MacIOState *k2 = K2_MACIO(d);
    MacIOState *macio = MACIO(d);
    SysBusDevice *pic = SYS_BUS_DEVICE(&k2->pic);

    qdev_prop_set_uint64(DEVICE(d), "frequency", TB_FREQ);
    qdev_prop_set_chr(DEVICE(&macio->escc), "chrA", serial_hd(0));
    qdev_prop_set_chr(DEVICE(&macio->escc), "chrB", serial_hd(1));
    qdev_prop_set_uint32(DEVICE(pic), "nb_cpus", machine->smp.cpus);
    if (machine->audiodev) {
        qdev_prop_set_string(DEVICE(&k2->i2s), "audiodev", machine->audiodev);
    }
    pci_realize_and_unref(d, g5_k2_bus(u3, U3_K2_MACIO), &error_fatal);

    for (int i = 0; i < U3_NUM_IRQS; i++) {
        qdev_connect_gpio_out(DEVICE(u3), i, qdev_get_gpio_in(DEVICE(pic), i));
    }
    for (int i = 0; i < machine->smp.cpus; i++) {
        DeviceState *cpu = DEVICE(cpus[i]);
        int out = i * OPENPIC_OUTPUT_NB;

        sysbus_connect_irq(pic, out + OPENPIC_OUTPUT_INT,
                           qdev_get_gpio_in(cpu, PPC970_INPUT_INT));
        sysbus_connect_irq(pic, out + OPENPIC_OUTPUT_CINT,
                           qdev_get_gpio_in(cpu, PPC970_INPUT_INT));
        sysbus_connect_irq(pic, out + OPENPIC_OUTPUT_MCK,
                           qdev_get_gpio_in(cpu, PPC970_INPUT_MCP));
        sysbus_connect_irq(pic, out + OPENPIC_OUTPUT_RESET,
                           qdev_get_gpio_in(cpu, PPC970_INPUT_HRESET));
        if (i) {
            qdev_connect_gpio_out_named(DEVICE(&k2->gpio), "cpu-reset", i,
                                        qdev_get_gpio_in(cpu,
                                                         PPC970_INPUT_SRESET));
        }
    }
    qdev_connect_gpio_out_named(DEVICE(&k2->gpio), "timebase-enable", 0,
                                qemu_allocate_irq(g5_set_timebase_enable, NULL,
                                                  0));
    return k2;
}

/*
 * Hard disks go to the two SATA ports, and what is left, like the optical
 * drives, to the ATA-100.
 */
static void g5_init_disks(U3State *u3, K2MacIOState *k2)
{
    DriveInfo *drives[K2_SATA_NUM_PORTS + 2];
    int nr_sata = 0, nr_ata = 0;
    PCIDevice *ata, *sata;

    ata = pci_new(PCI_DEVFN(13, 0), TYPE_K2_ATA);
    pci_realize_and_unref(ata, g5_k2_bus(u3, U3_K2_ATA), &error_fatal);
    qdev_connect_gpio_out_named(DEVICE(ata), "dma", 0,
                                qdev_get_gpio_in(DEVICE(&k2->pic),
                                                 K2_ATA_DMA_IRQ));
    sata = pci_create_simple(g5_k2_bus(u3, U3_K2_SATA), PCI_DEVFN(12, 0),
                             TYPE_K2_SATA);

    ide_drive_get(drives, ARRAY_SIZE(drives));
    for (int i = 0; i < ARRAY_SIZE(drives); i++) {
        if (!drives[i]) {
            continue;
        }
        if (!drives[i]->media_cd && nr_sata < K2_SATA_NUM_PORTS) {
            ide_bus_create_drive(&PCI_IDE(sata)->bus[nr_sata++], 0, drives[i]);
        } else if (nr_ata < 2) {
            ide_bus_create_drive(&K2_ATA(ata)->ide.bus, nr_ata++, drives[i]);
        } else {
            error_report("too many IDE drives");
            exit(1);
        }
    }
}

static void g5_init_usb(U3State *u3)
{
    USBBus *bus;

    for (int i = 0; i < 2; i++) {
        PCIDevice *d = pci_create_simple(g5_k2_bus(u3, U3_K2_MACIO),
                                         PCI_DEVFN(8 + i, 0), "pci-ohci");

        pci_config_set_device_id(d->config, PCI_DEVICE_ID_APPLE_K2_USB);
        if (i == 0) {
            bus = USB_BUS(QLIST_FIRST(&DEVICE(d)->child_bus));
            usb_create_simple(bus, "usb-kbd");
            usb_create_simple(bus, "usb-mouse");
        }
    }
}

static void g5_init_network(U3State *u3, const char *default_nic)
{
    PCIDevice *d = pci_new(PCI_DEVFN(15, 0), "sungem");

    /* The K2 has its PHY there */
    qdev_prop_set_uint32(DEVICE(d), "phy_addr", 1);
    if (qemu_configure_nic_device(DEVICE(d), true, NULL)) {
        pci_realize_and_unref(d, g5_k2_bus(u3, U3_K2_GMAC), &error_fatal);
        pci_config_set_device_id(d->config, PCI_DEVICE_ID_APPLE_K2_GMAC);
    } else {
        object_unref(d);
    }
    pci_init_nic_devices(PCI_HOST_BRIDGE(&u3->agp)->bus, default_nic);
}

static void g5_init_nvram(void)
{
    DriveInfo *drive = drive_get(IF_MTD, 0, 0);
    DeviceState *dev = qdev_new(TYPE_MACIO_NVRAM);

    qdev_prop_set_uint32(dev, "size", CORE99_NVRAM_SIZE);
    qdev_prop_set_bit(dev, "core99-flash", true);
    qdev_prop_set_bit(dev, "core99-keep", true);
    if (drive) {
        qdev_prop_set_drive(dev, "drive", blk_by_legacy_dinfo(drive));
    }
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    /* In front of the ROM */
    sysbus_mmio_map_overlap(SYS_BUS_DEVICE(dev), 0, NVRAM_BASE, 1);
}

static void g5_init_fw_cfg(MachineState *machine, uint64_t low_ram_size,
                           const G5BootInfo *info)
{
    DeviceState *dev = qdev_new(TYPE_FW_CFG_MEM);
    FWCfgState *fw_cfg = FW_CFG(dev);
    g_autofree char *filename = NULL;
    gchar *ndrv;
    gsize ndrv_size;

    qdev_prop_set_uint32(dev, "data_width", 1);
    qdev_prop_set_bit(dev, "dma_enabled", false);
    object_property_add_child(OBJECT(machine), TYPE_FW_CFG, OBJECT(fw_cfg));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    /* In front of the I/O space of the AGP bus */
    sysbus_mmio_map_overlap(SYS_BUS_DEVICE(dev), 0, FW_CFG_BASE, 1);
    sysbus_mmio_map_overlap(SYS_BUS_DEVICE(dev), 1, FW_CFG_BASE + 2, 1);

    fw_cfg_add_i16(fw_cfg, FW_CFG_NB_CPUS, machine->smp.cpus);
    fw_cfg_add_i16(fw_cfg, FW_CFG_MAX_CPUS, machine->smp.max_cpus);
    fw_cfg_add_i64(fw_cfg, FW_CFG_RAM_SIZE, low_ram_size);
    fw_cfg_add_i64(fw_cfg, FW_CFG_PPC_HIGH_RAM_SIZE,
                   machine->ram_size - low_ram_size);
    fw_cfg_add_i16(fw_cfg, FW_CFG_MACHINE_ID, ARCH_MAC99_U3);
    fw_cfg_add_i32(fw_cfg, FW_CFG_KERNEL_ADDR, info->kernel_base);
    fw_cfg_add_i32(fw_cfg, FW_CFG_KERNEL_SIZE, info->kernel_size);
    fw_cfg_add_i32(fw_cfg, FW_CFG_KERNEL_CMDLINE, info->cmdline_base);
    fw_cfg_add_i32(fw_cfg, FW_CFG_INITRD_ADDR, info->initrd_base);
    fw_cfg_add_i32(fw_cfg, FW_CFG_INITRD_SIZE, info->initrd_size);
    fw_cfg_add_i16(fw_cfg, FW_CFG_BOOT_DEVICE, info->device);

    fw_cfg_add_i16(fw_cfg, FW_CFG_PPC_WIDTH, graphic_width);
    fw_cfg_add_i16(fw_cfg, FW_CFG_PPC_HEIGHT, graphic_height);
    fw_cfg_add_i16(fw_cfg, FW_CFG_PPC_DEPTH, graphic_depth);

    fw_cfg_add_i32(fw_cfg, FW_CFG_PPC_VIACONFIG, VIA_CONFIG_PMU);
    fw_cfg_add_i32(fw_cfg, FW_CFG_PPC_IS_KVM, false);
    fw_cfg_add_i32(fw_cfg, FW_CFG_PPC_TBFREQ, TB_FREQ);
    fw_cfg_add_i32(fw_cfg, FW_CFG_PPC_CLOCKFREQ, CPU_FREQ);
    fw_cfg_add_i32(fw_cfg, FW_CFG_PPC_BUSFREQ, BUS_FREQ);
    fw_cfg_add_i32(fw_cfg, FW_CFG_PPC_NVRAM_ADDR, NVRAM_BASE);
    fw_cfg_add_i32(fw_cfg, FW_CFG_PPC_NVRAM_FLAT, true);

    /* Driver of Mac OS for the VGA card */
    filename = qemu_find_file(QEMU_FILE_TYPE_BIOS, NDRV_VGA_FILENAME);
    if (filename && g_file_get_contents(filename, &ndrv, &ndrv_size, NULL)) {
        fw_cfg_add_file(fw_cfg, "ndrv/qemu_vga.ndrv", ndrv, ndrv_size);
    }

    qemu_register_boot_set(g5_fw_cfg_boot_set, fw_cfg);
}

static void g5_init(MachineState *machine)
{
    MachineClass *mc = MACHINE_GET_CLASS(machine);
    g_autofree PowerPCCPU **cpus = g_new0(PowerPCCPU *, machine->smp.cpus);
    G5BootInfo boot_info = {};
    uint64_t low_ram_size;
    K2MacIOState *k2;
    U3State *u3;

    g5_init_cpus(machine, cpus);
    low_ram_size = g5_init_ram(machine);
    g5_init_firmware(machine);
    g5_load_kernel(machine, low_ram_size, &boot_info);

    u3 = U3(qdev_new(TYPE_U3));
    object_property_add_child(OBJECT(machine), "u3", OBJECT(u3));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(u3), &error_fatal);

    k2 = g5_init_macio(machine, u3, cpus);
    g5_init_disks(u3, k2);
    machine->usb |= defaults_enabled() && !machine->usb_disabled;
    if (machine->usb) {
        g5_init_usb(u3);
    }
    pci_vga_init(PCI_HOST_BRIDGE(&u3->agp)->bus);
    g5_init_network(u3, mc->default_nic);

    /*
     * Only the devices of the board are on HyperTransport. Mac OS X loops for
     * ever if it finds another one there, as that has no interrupt. Cards go to
     * the bus of the AGP slot.
     */
    qbus_mark_full(BUS(PCI_HOST_BRIDGE(&u3->ht)->bus));
    for (int i = 0; i < U3_NUM_K2_BRIDGES; i++) {
        qbus_mark_full(BUS(g5_k2_bus(u3, i)));
    }

    if (!graphic_width) {
        graphic_width = 800;
        graphic_height = 600;
    }
    if (graphic_depth != 8 && graphic_depth != 15) {
        graphic_depth = 32;
    }

    g5_init_nvram();
    g5_init_fw_cfg(machine, low_ram_size, &boot_info);
}

/*
 * For bootindex: the names of the nodes that the firmware makes, for example
 * /ht@0/pci@7/k2-sata-root@c/k2-sata@0/disk@0
 */
static char *g5_get_dev_path(FWPathProvider *p, BusState *bus, DeviceState *dev)
{
    Object *obj = OBJECT(dev);
    int slot = object_dynamic_cast(obj, TYPE_PCI_DEVICE) ?
               PCI_SLOT(PCI_DEVICE(dev)->devfn) : 0;
    bool cd = object_dynamic_cast(obj, "ide-cd");

    if (object_dynamic_cast(obj, TYPE_U3_HT_HOST)) {
        return g_strdup("ht@0");
    }
    if (object_dynamic_cast(obj, TYPE_PCI_BRIDGE)) {
        return g_strdup_printf("pci@%x", slot);
    }
    if (object_dynamic_cast(obj, TYPE_K2_SATA)) {
        return g_strdup_printf("k2-sata-root@%x", slot);
    }
    if (object_dynamic_cast(obj, TYPE_MACIO_IDE)) {
        /* A sysbus device, so the PCI device it is in would be missing */
        g_autofree char *path = qdev_get_fw_dev_path(DEVICE(obj->parent));

        return g_strdup(path + 1);
    }
    if (object_dynamic_cast(obj, TYPE_K2_ATA)) {
        return g_strdup_printf("ata-6@%x", slot);
    }
    if (cd || object_dynamic_cast(obj, "ide-hd")) {
        const char *name = cd ? "cdrom" : "disk";

        if (object_dynamic_cast(OBJECT(bus->parent), TYPE_K2_SATA)) {
            return g_strdup_printf("k2-sata@%x/%s@0", IDE_BUS(bus)->bus_id,
                                   name);
        }
        return g_strdup_printf("%s@%x", name,
                               (int)object_property_get_uint(obj, "unit",
                                                             &error_abort));
    }
    if (object_dynamic_cast(obj, "virtio-blk-device")) {
        return g_strdup("disk");
    }
    return NULL;
}

static void g5_machine_class_init(ObjectClass *oc, const void *data)
{
    static const char * const valid_cpu_types[] = {
        POWERPC_CPU_TYPE_NAME("970_v2.2"),
        POWERPC_CPU_TYPE_NAME("970fx_v1.0"),
        POWERPC_CPU_TYPE_NAME("970fx_v2.0"),
        POWERPC_CPU_TYPE_NAME("970fx_v2.1"),
        POWERPC_CPU_TYPE_NAME("970fx_v3.0"),
        POWERPC_CPU_TYPE_NAME("970fx_v3.1"),
        NULL
    };
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "Apple Power Mac G5 (PowerMac7,3)";
    mc->init = g5_init;
    mc->block_default_type = IF_IDE;
    /* As many as there are soft reset lines */
    mc->max_cpus = MACIO_GPIO_MAX_CPUS;
    mc->default_boot_order = "cd";
    mc->default_display = "std";
    mc->default_nic = "sungem";
    mc->default_cpu_type = POWERPC_CPU_TYPE_NAME("970fx_v3.1");
    mc->valid_cpu_types = valid_cpu_types;
    mc->default_ram_id = "powermac.ram";
    mc->default_ram_size = 1 * GiB;
    mc->ignore_boot_device_suffixes = true;
    machine_add_audiodev_property(mc);
    FW_PATH_PROVIDER_CLASS(oc)->get_dev_path = g5_get_dev_path;
}

static const TypeInfo g5_machine_types[] = {
    {
        .name = TYPE_POWERMAC_G5_MACHINE,
        .parent = TYPE_MACHINE,
        .class_init = g5_machine_class_init,
        .interfaces = (const InterfaceInfo[]) {
            { TYPE_FW_PATH_PROVIDER },
            { }
        },
    },
};

DEFINE_TYPES(g5_machine_types)
