/*
 * QTest for the NVRAM of the mac99 machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qemu/bswap.h"

#define NVRAM_BASE 0xfff04000
#define NVRAM_SIZE 0x4000
#define BANK_SIZE  0x2000
#define BANK(n)    (NVRAM_BASE + (n) * BANK_SIZE)

static uint8_t partition_checksum(const uint8_t *p)
{
    int i, sum = p[0];

    for (i = 2; i < 16; i++) {
        sum += p[i];
        sum = (sum + (sum >> 8)) & 0xff;
    }
    return sum;
}

static uint32_t adler32(const uint8_t *p, int len)
{
    uint32_t a = 1, b = 0;

    while (len--) {
        a = (a + *p++) % 65521;
        b = (b + a) % 65521;
    }
    return b << 16 | a;
}

/* Walk the partitions, as OpenBIOS and Mac OS X do, and find one of them */
static int find_partition(const uint8_t *data, int size, const char *name)
{
    int offset, len, found = -1;

    for (offset = 0; offset < size; offset += len) {
        const uint8_t *p = data + offset;

        len = (p[2] << 8 | p[3]) * 16;
        g_assert_cmpint(len, >, 0);
        g_assert_cmphex(p[1], ==, partition_checksum(p));
        if (!strncmp((const char *)p + 4, name, 12)) {
            found = offset;
        }
    }
    g_assert_cmpint(offset, ==, size);
    return found;
}

static const char *find_variable(const uint8_t *partition, const char *name)
{
    const char *p = (const char *)partition + 16;

    while (*p) {
        if (g_str_has_prefix(p, name) && p[strlen(name)] == '=') {
            return p + strlen(name) + 1;
        }
        p += strlen(p) + 1;
    }
    return NULL;
}

static QTestState *core99_start(void)
{
    return qtest_init("-M mac99,core99-nvram=on -prom-env boot-args=-v "
                      "-uuid 00000000-ffff-1234-5678-9abcdef01200");
}

static void test_core99_layout(void)
{
    static const uint8_t uuid[] = {
        0xff, 0x04, 0xff, 0x82, 0x12, 0x34, 0x56, 0x78,
        0x9a, 0xbc, 0xde, 0xf0, 0x12, 0xff, 0x01, 0x00
    };
    g_autofree uint8_t *data = g_malloc(NVRAM_SIZE);
    const uint8_t *bank = data + BANK_SIZE;
    QTestState *qts = core99_start();
    const char *value;
    int offset;

    qtest_memread(qts, NVRAM_BASE, data, NVRAM_SIZE);

    /* OpenBIOS uses the last partition with the signature 0x70 */
    offset = find_partition(data, NVRAM_SIZE, "system");
    g_assert_cmpint(offset, ==, 0);
    g_assert_cmphex(data[offset], ==, 0x70);
    g_assert_cmpstr(find_variable(data + offset, "boot-args"), ==, "-v");

    /* The bank of Mac OS X */
    g_assert_cmphex(bank[0], ==, 0x5a);
    g_assert_cmphex(ldl_be_p(bank + 16), ==,
                    adler32(bank + 20, BANK_SIZE - 20));
    offset = find_partition(bank, BANK_SIZE, "common");
    g_assert_cmpint(offset, >, 0);
    g_assert_cmphex(bank[offset], !=, 0x70);
    g_assert_cmpstr(find_variable(bank + offset, "boot-args"), ==, "");
    value = find_variable(bank + offset, "platform-uuid");
    g_assert_nonnull(value);
    g_assert_cmpmem(value, sizeof(uuid), uuid, sizeof(uuid));

    qtest_quit(qts);
}

static void test_core99_flash(void)
{
    g_autofree uint8_t *old = g_malloc(NVRAM_SIZE);
    g_autofree uint8_t *data = g_malloc(NVRAM_SIZE);
    QTestState *qts = core99_start();
    int i;

    qtest_memread(qts, NVRAM_BASE, old, NVRAM_SIZE);

    /* Firmware writes to it like to RAM, whatever the values are */
    for (i = 0x100; i < 0x200; i++) {
        qtest_writeb(qts, BANK(0) + i, i);
    }
    for (i = 0x100; i < 0x200; i++) {
        g_assert_cmphex(qtest_readb(qts, BANK(0) + i), ==, (uint8_t)i);
    }

    /* Not an erase without the confirmation */
    qtest_writeb(qts, BANK(1), 0x20);
    qtest_writeb(qts, BANK(1), 0xff);
    qtest_writeb(qts, BANK(1), 0xff);
    qtest_memread(qts, BANK(1), data, BANK_SIZE);
    g_assert_cmpmem(data, BANK_SIZE, old + BANK_SIZE, BANK_SIZE);

    /* Erase the first bank only */
    qtest_writeb(qts, BANK(0), 0x20);
    qtest_writeb(qts, BANK(0), 0xd0);
    g_assert_cmphex(qtest_readb(qts, BANK(0)), ==, 0x80);
    qtest_writeb(qts, BANK(0), 0xff);
    qtest_memread(qts, NVRAM_BASE, data, NVRAM_SIZE);
    for (i = 0; i < BANK_SIZE; i++) {
        g_assert_cmphex(data[i], ==, 0xff);
    }
    g_assert_cmpmem(data + BANK_SIZE, BANK_SIZE, old + BANK_SIZE, BANK_SIZE);

    /* Program it, which can only clear bits */
    for (i = 0; i < 0x100; i++) {
        qtest_writeb(qts, BANK(0) + i, 0x40);
        qtest_writeb(qts, BANK(0) + i, i);
        qtest_writeb(qts, BANK(0), 0x70);
        g_assert_cmphex(qtest_readb(qts, BANK(0)), ==, 0x80);
    }
    qtest_writeb(qts, BANK(0) + 0x55, 0x40);
    qtest_writeb(qts, BANK(0) + 0x55, 0x0f);
    qtest_writeb(qts, BANK(0), 0xff);
    for (i = 0; i < 0x100; i++) {
        g_assert_cmphex(qtest_readb(qts, BANK(0) + i), ==,
                        i == 0x55 ? 0x05 : i);
    }

    /* A reset brings back the first contents */
    qtest_system_reset(qts);
    qtest_memread(qts, NVRAM_BASE, data, NVRAM_SIZE);
    g_assert_cmpmem(data, NVRAM_SIZE, old, NVRAM_SIZE);

    qtest_quit(qts);
}

/* The default: 8 KB of RAM, each byte at two addresses, kept over a reset */
static void test_default(void)
{
    QTestState *qts = qtest_init("-M mac99");
    int i;

    for (i = 0; i < 0x100; i++) {
        qtest_writeb(qts, NVRAM_BASE + 2 * i, i);
    }
    qtest_system_reset(qts);
    for (i = 0; i < 0x100; i++) {
        g_assert_cmphex(qtest_readb(qts, NVRAM_BASE + 2 * i), ==, i);
        g_assert_cmphex(qtest_readb(qts, NVRAM_BASE + 2 * i + 1), ==, i);
    }

    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/macio-nvram/default", test_default);
    qtest_add_func("/macio-nvram/core99/layout", test_core99_layout);
    qtest_add_func("/macio-nvram/core99/flash", test_core99_flash);

    return g_test_run();
}
