/*
 * Test for the ranges of written pages in hvdbt
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "../../target/i386/tcg/system/hvdbt-write-span.h"

#define PAGE 4096
#define PAGES 256

static void check(const HvdbtWriteSpan *span, const bool *written)
{
    g_assert_cmpuint(span->count, <=, ARRAY_SIZE(span->ranges));
    for (unsigned i = 0; i < span->count; i++) {
        g_assert_cmpuint(span->ranges[i].first % PAGE, ==, 0);
        g_assert_cmpuint(span->ranges[i].last % PAGE, ==, 0);
        g_assert_cmpuint(span->ranges[i].first, <=, span->ranges[i].last);
        if (i) {
            g_assert_cmpuint(span->ranges[i - 1].last, <,
                             span->ranges[i].first);
        }
    }
    for (uint64_t page = 0; page < PAGES; page++) {
        bool found = false;

        for (unsigned i = 0; i < span->count; i++) {
            found |= page * PAGE >= span->ranges[i].first &&
                     page * PAGE <= span->ranges[i].last;
        }
        g_assert(found || !written[page]);
    }
}

static void test_random(void)
{
    for (int round = 0; round < 1000; round++) {
        HvdbtWriteSpan span = { };
        bool written[PAGES] = { };

        for (int i = 0; i < 20; i++) {
            uint64_t at = g_test_rand_int_range(0, PAGES * PAGE);
            uint64_t len = g_test_rand_int_range(1, 3 * PAGE);

            len = MIN(len, PAGES * PAGE - at);
            hvdbt_write_span_note(&span, at, len, PAGE);
            for (uint64_t p = at / PAGE; p <= (at + len - 1) / PAGE; p++) {
                written[p] = true;
            }
            check(&span, written);
        }
    }
}

/* Few ranges have to stay exact, or RAM is scanned for no reason. */
static void test_exact(void)
{
    HvdbtWriteSpan span = { };

    hvdbt_write_span_note(&span, 10 * PAGE + 8, 8, PAGE);
    hvdbt_write_span_note(&span, 200 * PAGE - 4, 8, PAGE);
    hvdbt_write_span_note(&span, 11 * PAGE, 1, PAGE);
    g_assert_cmpuint(span.count, ==, 2);
    g_assert_cmpuint(span.ranges[0].first, ==, 10 * PAGE);
    g_assert_cmpuint(span.ranges[0].last, ==, 11 * PAGE);
    g_assert_cmpuint(span.ranges[1].first, ==, 199 * PAGE);
    g_assert_cmpuint(span.ranges[1].last, ==, 200 * PAGE);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/hvdbt/write-span/random", test_random);
    g_test_add_func("/hvdbt/write-span/exact", test_exact);
    return g_test_run();
}
