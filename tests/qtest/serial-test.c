/*
 * QTest for the receive FIFO of a 16550A UART
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/sockets.h"
#include "libqtest.h"

#define COM1        0x3f8
#define RBR         (COM1 + 0)
#define FCR         (COM1 + 2)
#define LSR         (COM1 + 5)
#define FCR_ENABLE  0x01
#define FCR_CLEAR_RX 0x02
#define FCR_LEVEL_14 0xc0
#define LSR_DR      0x01
#define FIFO_LEN    16
#define FIRST       0x20    /* the multiplexer looks at control characters */

static bool wait_for_data(QTestState *qts)
{
    for (int i = 0; i < 1000; i++) {
        if (qtest_inb(qts, LSR) & LSR_DR) {
            return true;
        }
        g_usleep(1000);
    }
    return false;
}

/* What is in the FIFO goes, and what did not fit into it comes */
static void test_clear_full_fifo(void)
{
    uint8_t data[2 * FIFO_LEN];
    QTestState *qts;
    int fds[2], first;

    for (int i = 0; i < sizeof(data); i++) {
        data[i] = FIRST + i;
    }
    g_assert_cmpint(socketpair(PF_UNIX, SOCK_STREAM, 0, fds), ==, 0);
    /* A backend that waits until it is told that there is room */
    qts = qtest_initf("-M pc -chardev socket,id=c,fd=%d,mux=on "
                      "-serial chardev:c", fds[1]);
    close(fds[1]);

    qtest_outb(qts, FCR, FCR_ENABLE | FCR_CLEAR_RX | FCR_LEVEL_14);
    g_assert_cmpint(write(fds[0], data, sizeof(data)), ==, sizeof(data));
    g_assert_true(wait_for_data(qts));
    /* Let it get full */
    g_usleep(100000);

    qtest_outb(qts, FCR, FCR_ENABLE | FCR_CLEAR_RX | FCR_LEVEL_14);
    g_assert_true(wait_for_data(qts));
    first = qtest_inb(qts, RBR);
    /* It takes one at a time from the interrupt level on */
    g_assert_cmpint(first, >, FIRST);
    g_assert_cmpint(first, <=, FIRST + FIFO_LEN);

    qtest_quit(qts);
    close(fds[0]);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/serial/clear-full-fifo", test_clear_full_fifo);
    return g_test_run();
}
