/*
 * Test the timeouts of qemu_poll_ns()
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/timer.h"

static void set_events(GPollFD *fd, int pipe_fd)
{
    *fd = (GPollFD){ .fd = pipe_fd, .events = G_IO_IN };
}

/* Never early, also not after an earlier timeout, whether it was over or not */
static void test_timeout(void)
{
    static const int64_t timeouts[] = {
        1, 300 * SCALE_US, 2 * SCALE_MS, 1500 * SCALE_US, 20 * SCALE_MS,
    };
    int fds[2];
    GPollFD fd;

    g_assert_true(g_unix_open_pipe(fds, FD_CLOEXEC, NULL));
    for (int i = 0; i < 100; i++) {
        int64_t timeout = timeouts[i % ARRAY_SIZE(timeouts)];
        int64_t start = get_clock();

        set_events(&fd, fds[0]);
        g_assert_cmpint(qemu_poll_ns(&fd, 1, timeout), ==, 0);
        g_assert_cmpint(fd.revents, ==, 0);
        /* The two clocks may differ a little. */
        g_assert_cmpint(get_clock() - start, >=,
                        timeout - timeout / 100 - 2 * SCALE_US);
        if (i % 3 == 0) {
            /* This one ends before its timeout. */
            g_assert_cmpint(write(fds[1], "", 1), ==, 1);
            g_assert_cmpint(qemu_poll_ns(&fd, 1, SCALE_MS), ==, 1);
            g_assert_cmpint(read(fds[0], &(char){ 0 }, 1), ==, 1);
        }
    }
    close(fds[0]);
    close(fds[1]);
}

#if defined(CONFIG_PPOLL) || defined(__APPLE__)
/* Not rounded up to a millisecond: at least one of many is on time. */
static void test_short(void)
{
    int64_t best = INT64_MAX;

    for (int i = 0; i < 100; i++) {
        int64_t start = get_clock();

        qemu_poll_ns(NULL, 0, 50 * SCALE_US);
        best = MIN(best, get_clock() - start);
    }
    g_assert_cmpint(best, <, 700 * SCALE_US);
}
#endif

/* What it returns does not count anything but the caller's descriptors. */
static void test_ready(void)
{
    static const int64_t timeouts[] = { -1, 0, 1, NANOSECONDS_PER_SECOND };
    int fds[2];
    GPollFD fd[2];

    g_assert_true(g_unix_open_pipe(fds, FD_CLOEXEC, NULL));
    g_assert_cmpint(write(fds[1], "", 1), ==, 1);
    for (int i = 0; i < ARRAY_SIZE(timeouts); i++) {
        set_events(&fd[0], fds[0]);
        fd[1] = (GPollFD){ .fd = fds[1], .events = G_IO_OUT };
        g_assert_cmpint(qemu_poll_ns(fd, 2, timeouts[i]), ==, 2);
        g_assert_cmpint(fd[0].revents, ==, G_IO_IN);
        g_assert_cmpint(fd[1].revents, ==, G_IO_OUT);
    }
    g_assert_cmpint(qemu_poll_ns(NULL, 0, 0), ==, 0);
    g_assert_cmpint(qemu_poll_ns(NULL, 0, SCALE_MS), ==, 0);
    close(fds[0]);
    close(fds[1]);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/poll-ns/timeout", test_timeout);
    g_test_add_func("/poll-ns/ready", test_ready);
#if defined(CONFIG_PPOLL) || defined(__APPLE__)
    g_test_add_func("/poll-ns/short", test_short);
#endif
    return g_test_run();
}
