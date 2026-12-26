/*
 * QTest for the registers of the hardware cursor for Mac OS 9 of the VGA card
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "libqos/pci-pc.h"
#include "qemu/units.h"
#include "qobject/qdict.h"

#define REGS        0x800
#define ID          (REGS + 0x00)
#define STATUS      (REGS + 0x0c)
#define CTRL        (REGS + 0x10)
#define POSITION    (REGS + 0x14)
#define HOTSPOT     (REGS + 0x18)
#define SIZE        (REGS + 0x1c)
#define DEFINE      (REGS + 0x20)
#define OFFSET      (REGS + 0x24)
#define ID_VALUE    0x50564d43

typedef struct Card {
    QTestState *qts;
    QPCIBus *bus;
    QPCIDevice *dev;
    QPCIBar regs;
} Card;

static void card_start(Card *c, const char *options)
{
    c->qts = qtest_initf("-M pc -vga none -device VGA,addr=4.0%s", options);
    c->bus = qpci_new_pc(c->qts, NULL);
    c->dev = qpci_device_find(c->bus, QPCI_DEVFN(4, 0));
    g_assert_nonnull(c->dev);
    qpci_device_enable(c->dev);
    c->regs = qpci_iomap(c->dev, 2, NULL);
}

static void card_stop(Card *c)
{
    g_free(c->dev);
    qpci_free_pc(c->bus);
    qtest_quit(c->qts);
}

static uint32_t rd(Card *c, uint32_t reg)
{
    return qpci_io_readl(c->dev, c->regs, reg);
}

static void wr(Card *c, uint32_t reg, uint32_t value)
{
    qpci_io_writel(c->dev, c->regs, reg, value);
}

static uint32_t define(Card *c, uint32_t size, uint32_t hotspot)
{
    wr(c, SIZE, size);
    wr(c, HOTSPOT, hotspot);
    wr(c, DEFINE, 1);
    return rd(c, STATUS);
}

static void test_off(void)
{
    Card c;

    card_start(&c, "");
    g_assert_cmphex(rd(&c, ID), !=, ID_VALUE);
    card_stop(&c);
}

static void test_registers(void)
{
    static const int sizes[] = { 1, 2, 16, 512 };
    Card c;

    for (int i = 0; i < ARRAY_SIZE(sizes); i++) {
        g_autofree char *options =
            g_strdup_printf(",mac-accel=on,vgamem_mb=%d", sizes[i]);

        card_start(&c, options);
        g_assert_cmphex(rd(&c, ID), ==, ID_VALUE);
        g_assert_cmphex(rd(&c, OFFSET), ==, sizes[i] * MiB - 16 * KiB);
        g_assert_cmphex(define(&c, 64, 63 << 16 | 63), ==, 0);
        card_stop(&c);
    }

    card_start(&c, ",mac-accel=on");
    g_assert_cmphex(define(&c, 32, 31 << 16 | 1), ==, 0);
    g_assert_cmphex(define(&c, 33, 0), ==, 0x102);
    g_assert_cmphex(define(&c, 0xffffffff, 0), ==, 0x102);
    g_assert_cmphex(define(&c, 32, 32), ==, 0x202);
    g_assert_cmphex(define(&c, 32, 0xffffffff), ==, 0x202);
    wr(&c, CTRL, 0xffffffff);
    g_assert_cmphex(rd(&c, CTRL), ==, 1);
    wr(&c, POSITION, 0x80007fff);
    g_assert_cmphex(rd(&c, POSITION), ==, 0x80007fff);
    wr(&c, OFFSET, 0);
    g_assert_cmphex(rd(&c, OFFSET), ==, 16 * MiB - 16 * KiB);

    qtest_system_reset(c.qts);
    qpci_iounmap(c.dev, c.regs);
    qpci_device_enable(c.dev);
    c.regs = qpci_iomap(c.dev, 2, NULL);
    g_assert_cmphex(rd(&c, CTRL), ==, 0);
    g_assert_cmphex(rd(&c, SIZE), ==, 0);
    g_assert_cmphex(rd(&c, STATUS), ==, 0);
    card_stop(&c);
}

/* The state has the cursor that is shown, and what is set for the next one */
static void test_migration(void)
{
    g_autofree char *path = NULL;
    g_autofree char *uri = NULL;
    g_autofree char *options = NULL;
    Card c;
    int fd;

    fd = g_file_open_tmp("qtest-vga-XXXXXX", &path, NULL);
    g_assert_cmpint(fd, >=, 0);
    close(fd);
    uri = g_strdup_printf("file:%s", path);

    card_start(&c, ",mac-accel=on");
    g_assert_cmphex(define(&c, 32, 4 << 16 | 7), ==, 0);
    wr(&c, CTRL, 1);
    wr(&c, POSITION, 100 << 16 | 200);
    g_assert_cmphex(define(&c, 5, 6), ==, 0x102);
    qtest_qmp_assert_success(c.qts, "{ 'execute': 'migrate', "
                             "'arguments': { 'uri': %s } }", uri);
    qtest_qmp_eventwait(c.qts, "STOP");
    while (true) {
        QDict *r = qtest_qmp_assert_success_ref(c.qts, "{ 'execute': "
                                                "'query-migrate' }");
        bool done = !strcmp(qdict_get_str(r, "status"), "completed");

        g_assert_cmpstr(qdict_get_str(r, "status"), !=, "failed");
        qobject_unref(r);
        if (done) {
            break;
        }
        g_usleep(1000);
    }
    card_stop(&c);

    options = g_strdup_printf(",mac-accel=on -incoming %s", uri);
    c.qts = qtest_initf("-M pc -vga none -device VGA,addr=4.0%s", options);
    qtest_qmp_eventwait(c.qts, "RESUME");
    c.bus = qpci_new_pc(c.qts, NULL);
    c.dev = qpci_device_find(c.bus, QPCI_DEVFN(4, 0));
    c.regs = qpci_iomap(c.dev, 2, NULL);
    qpci_device_enable(c.dev);
    g_assert_cmphex(rd(&c, CTRL), ==, 1);
    g_assert_cmphex(rd(&c, POSITION), ==, 100 << 16 | 200);
    g_assert_cmphex(rd(&c, SIZE), ==, 5);
    g_assert_cmphex(rd(&c, HOTSPOT), ==, 6);
    g_assert_cmphex(rd(&c, STATUS), ==, 0x102);
    card_stop(&c);
    unlink(path);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    if (qtest_has_device("VGA")) {
        qtest_add_func("/vga-mac-accel/off", test_off);
        qtest_add_func("/vga-mac-accel/registers", test_registers);
        qtest_add_func("/vga-mac-accel/migration", test_migration);
    }
    return g_test_run();
}
