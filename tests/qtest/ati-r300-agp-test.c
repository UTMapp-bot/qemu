/*
 * ATI Radeon 9700 on the AGP bus of the mac99 machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "libqtest.h"
#include "hw/pci/pci_regs.h"
#include "standard-headers/linux/qemu_fw_cfg.h"
#include "../../hw/display/r300/r300_regs.h"

#define FW_CFG          0xf0000510
#define CONFIG_ADDR     0xf2800000
#define CONFIG_DATA     0xf2c00000
#define MMIO            0xa0000000
#define BRIDGE          (11 << 3)
#define CARD            (15 << 3)

#define GART            0x100000        /* the page table */
#define PAGE            0x200000        /* what it points to */
#define APERTURE        0x10000000      /* in the address space of the card */

/* The bridge and the card are little endian, the machine is not. */
static uint32_t rd(QTestState *qts, uint32_t addr)
{
    return bswap32(qtest_readl(qts, addr));
}

static void wr(QTestState *qts, uint32_t addr, uint32_t val)
{
    qtest_writel(qts, addr, bswap32(val));
}

static uint32_t config_read(QTestState *qts, unsigned devfn, unsigned reg)
{
    wr(qts, CONFIG_ADDR, 1u << 31 | devfn << 8 | reg);
    return rd(qts, CONFIG_DATA);
}

static void config_write(QTestState *qts, unsigned devfn, unsigned reg,
                         uint32_t val)
{
    wr(qts, CONFIG_ADDR, 1u << 31 | devfn << 8 | reg);
    wr(qts, CONFIG_DATA, val);
}

static void test_agp(void)
{
    QTestState *qts = qtest_init("-M mac99,via=pmu,agp=on -cpu 7400 "
                               "-vga none -nic none "
                                 "-display none -device ati-radeon-9700,"
                                 "addr=0f.0,vgamem_mb=64,renderer=software");
    unsigned cap = config_read(qts, BRIDGE, PCI_CAPABILITY_LIST) & 0xff;

    g_assert_cmphex(config_read(qts, BRIDGE, cap) & 0xff, ==, PCI_CAP_ID_AGP);
    g_assert_cmphex(config_read(qts, CARD, PCI_VENDOR_ID), ==, 0x4e441002);
    config_write(qts, CARD, PCI_BASE_ADDRESS_2, MMIO);
    config_write(qts, CARD, PCI_COMMAND, PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);

    /* the second page of the aperture is there, the first one is not */
    config_write(qts, BRIDGE, 0x8c, GART | 1);
    config_write(qts, BRIDGE, 0x90, 0);
    wr(qts, GART, 0);
    wr(qts, GART + 4, PAGE | 1);
    qtest_writel(qts, PAGE + 0x20, 0x11223344);
    qtest_writel(qts, PAGE + 0x40, 0);

    wr(qts, MMIO + R_MC_FB_LOCATION, 0xf3fff000);
    wr(qts, MMIO + R_MC_AGP_LOCATION,
       ((APERTURE + 0x0fff0000) & 0xffff0000) | APERTURE >> 16);
    wr(qts, MMIO + R_AGP_BASE, 0);
    wr(qts, MMIO + R_CP_DMA_SRC, APERTURE + 0x1020);
    wr(qts, MMIO + R_CP_DMA_DST, APERTURE + 0x1040);
    wr(qts, MMIO + R_CP_DMA_CMD, 4);
    g_assert_cmphex(qtest_readl(qts, PAGE + 0x40), ==, 0x11223344);

    wr(qts, MMIO + R_CP_DMA_SRC, APERTURE + 0x20);
    wr(qts, MMIO + R_CP_DMA_CMD, 4);
    g_assert_cmphex(qtest_readl(qts, PAGE + 0x40), ==, 0x11223344);
    qtest_quit(qts);
}

/* The size and the first four bytes of a file for the firmware */
static uint32_t firmware_file(QTestState *qts, const char *name, char *magic)
{
    struct fw_cfg_file file;
    uint32_t count;

    qtest_writew(qts, FW_CFG, FW_CFG_FILE_DIR);
    for (int i = 0; i < sizeof(count); i++) {
        ((uint8_t *)&count)[i] = qtest_readb(qts, FW_CFG + 2);
    }
    for (count = be32_to_cpu(count); count; count--) {
        for (int i = 0; i < sizeof(file); i++) {
            ((uint8_t *)&file)[i] = qtest_readb(qts, FW_CFG + 2);
        }
        if (!strcmp(file.name, name)) {
            qtest_writew(qts, FW_CFG, be16_to_cpu(file.select));
            for (int i = 0; i < 4; i++) {
                magic[i] = qtest_readb(qts, FW_CFG + 2);
            }
            return be32_to_cpu(file.size);
        }
    }
    return 0;
}

/* The card replaces the driver for Mac OS that is for QEMU's VGA */
static void test_mac_os_driver(void)
{
    const char *name = "ndrv/qemu_vga.ndrv";
    QTestState *qts = qtest_init("-M mac99 -cpu 7400 -vga none -nic none -display none");
    char magic[5] = "";
    uint32_t other = firmware_file(qts, name, magic);
    uint32_t size;

    qtest_quit(qts);
    qts = qtest_init("-M mac99 -cpu 7400 -vga none -nic none -display none "
                     "-device ati-radeon-9700,renderer=software");
    size = firmware_file(qts, name, magic);
    qtest_quit(qts);
    g_assert_cmpuint(other, !=, 0);
    g_assert_cmpuint(size, !=, 0);
    g_assert_cmpuint(size, !=, other);
    g_assert_cmpstr(magic, ==, "Joy!");
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("ati-r300/agp", test_agp);
    qtest_add_func("ati-r300/mac-os-driver", test_mac_os_driver);
    return g_test_run();
}
