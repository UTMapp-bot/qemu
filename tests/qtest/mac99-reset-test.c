/*
 * QTest for the reset of the mac99 machine: what the CPU has when the firmware
 * starts for the second time
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qemu/bswap.h"

#define DATA        0x1000
#define DECREMENTER 0x01000000

/* Stores what it finds, sets something else, and stops */
static const uint32_t firmware[] = {
    0x38601000,                         /* li    r3,DATA */
    0x7cb602a6,                         /* mfdec r5 */
    0x90a30004,                         /* stw   r5,4(r3) */
    0x7cd882a6,                         /* mfdbatu r6,0 */
    0x90c30008,                         /* stw   r6,8(r3) */
    0x3ca00000 | DECREMENTER >> 16,     /* lis   r5,DECREMENTER@h */
    0x7cb603a6,                         /* mtdec r5 */
    0x7cb883a6,                         /* mtdbatu 0,r5 */
    0x80830000,                         /* lwz   r4,0(r3) */
    0x38840001,                         /* addi  r4,r4,1 */
    0x90830000,                         /* stw   r4,0(r3) */
    0x48000000,                         /* b     . */
};

static void wait_for_start(QTestState *qts, uint32_t count)
{
    gint64 end = g_get_monotonic_time() + 60 * G_TIME_SPAN_SECOND;

    while (qtest_readl(qts, DATA) != count) {
        g_assert_cmpint(g_get_monotonic_time(), <, end);
        g_usleep(1000);
    }
}

static void test_reset(void)
{
    g_autofree char *path = NULL;
    g_autofree uint8_t *image = g_malloc0(4096);
    QTestState *qts;
    int fd;

    /* The CPU starts at 0x100 */
    for (int i = 0; i < ARRAY_SIZE(firmware); i++) {
        stl_be_p(image + 0x100 + i * 4, firmware[i]);
    }
    fd = g_file_open_tmp("qtest-mac99-XXXXXX", &path, NULL);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(write(fd, image, 4096), ==, 4096);
    close(fd);

    qts = qtest_initf("-M mac99 -accel tcg -vga none -bios %s", path);
    wait_for_start(qts, 1);
    g_assert_cmphex(qtest_readl(qts, DATA + 8), ==, 0);

    qtest_system_reset(qts);
    wait_for_start(qts, 2);
    /* The time that the guest had set does not go on */
    g_assert_cmphex(qtest_readl(qts, DATA + 4), >, DECREMENTER);
    g_assert_cmphex(qtest_readl(qts, DATA + 8), ==, 0);

    qtest_quit(qts);
    unlink(path);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    if (qtest_has_accel("tcg")) {
        qtest_add_func("mac99/reset", test_reset);
    }
    return g_test_run();
}
