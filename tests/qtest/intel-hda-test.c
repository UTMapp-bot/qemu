/*
 * QTest testcase for Intel HDA
 *
 * Copyright (c) 2014 SUSE LINUX Products GmbH
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include "libqtest-single.h"

#define HDA_ID "hda0"
#define AUDIODEV " -audiodev driver=none,id=audio0 "
#define AUDIODEV_REF "audiodev=audio0"
#define CODEC_DEVICES " -device hda-output,bus=" HDA_ID ".0," AUDIODEV_REF \
                      " -device hda-micro,bus=" HDA_ID ".0," AUDIODEV_REF \
                      " -device hda-duplex,bus=" HDA_ID ".0," AUDIODEV_REF

/* Tests only initialization */
static void ich6_test(void)
{
    qtest_start(AUDIODEV "-machine pc -device intel-hda,id=" HDA_ID CODEC_DEVICES);
    qtest_end();
}

static void ich9_test(void)
{
    qtest_start("-machine q35"
                AUDIODEV
                "-device ich9-intel-hda,bus=pcie.0,addr=1b.0,id="
                HDA_ID CODEC_DEVICES);
    qtest_end();
}

/*
 * https://gitlab.com/qemu-project/qemu/-/issues/542
 * Used to trigger:
 *  AddressSanitizer: stack-overflow
 */
static void test_issue542_ich6(void)
{
    QTestState *s;

    s = qtest_init("-nographic -nodefaults -M pc-q35-6.2 "
                   AUDIODEV
                   "-device intel-hda,id=" HDA_ID CODEC_DEVICES);

    qtest_outl(s, 0xcf8, 0x80000804);
    qtest_outw(s, 0xcfc, 0x06);
    qtest_bufwrite(s, 0xff0d060f, "\x03", 1);
    qtest_bufwrite(s, 0x0, "\x12", 1);
    qtest_bufwrite(s, 0x2, "\x2a", 1);
    qtest_writeb(s, 0x0, 0x12);
    qtest_writeb(s, 0x2, 0x2a);
    qtest_outl(s, 0xcf8, 0x80000811);
    qtest_outl(s, 0xcfc, 0x006a4400);
    qtest_bufwrite(s, 0x6a44005a, "\x01", 1);
    qtest_bufwrite(s, 0x6a44005c, "\x02", 1);
    qtest_bufwrite(s, 0x6a442050, "\x00\x00\x44\x6a", 4);
    qtest_bufwrite(s, 0x6a44204a, "\x01", 1);
    qtest_bufwrite(s, 0x6a44204c, "\x02", 1);
    qtest_bufwrite(s, 0x6a44005c, "\x02", 1);
    qtest_bufwrite(s, 0x6a442050, "\x00\x00\x44\x6a", 4);
    qtest_bufwrite(s, 0x6a44204a, "\x01", 1);
    qtest_bufwrite(s, 0x6a44204c, "\x02", 1);
    qtest_quit(s);
}

/*
 * The position of the DMA is the clock of the sound card for the guest
 */
#define HDA_BASE            0xe0000000
#define HDA_STREAM          (HDA_BASE + 0x100)      /* the first for output */
#define HDA_BDL             0x10000
#define HDA_DATA            0x20000
#define HDA_DATA_SIZE       0x10000
#define BYTES_PER_MS        (48 * 4)

static void hda_verb(QTestState *s, uint32_t nid, uint32_t verb)
{
    qtest_writel(s, HDA_BASE + 0x60, nid << 20 | verb);     /* IC, codec 0 */
    qtest_writew(s, HDA_BASE + 0x68, 1);                    /* IRS */
}

static QTestState *hda_play(void)
{
    QTestState *s = qtest_init("-nodefaults -M pc " AUDIODEV
                                "-device intel-hda,id=" HDA_ID ",addr=4 "
                                "-device hda-output,bus=" HDA_ID ".0,"
                                AUDIODEV_REF);

    qtest_outl(s, 0xcf8, 0x80002010);
    qtest_outl(s, 0xcfc, HDA_BASE);
    qtest_outl(s, 0xcf8, 0x80002004);
    qtest_outw(s, 0xcfc, 6);
    qtest_writel(s, HDA_BASE + 0x08, 1);                    /* GCTL */

    /* One buffer, for stream 1 */
    qtest_writeq(s, HDA_BDL, HDA_DATA);
    qtest_writel(s, HDA_BDL + 8, HDA_DATA_SIZE);
    qtest_writel(s, HDA_BDL + 12, 1);
    qtest_writel(s, HDA_STREAM + 0x08, HDA_DATA_SIZE);      /* CBL */
    qtest_writew(s, HDA_STREAM + 0x0c, 0);                  /* LVI */
    qtest_writew(s, HDA_STREAM + 0x12, 0x0011);             /* 48 kHz, 16 bit */
    qtest_writel(s, HDA_STREAM + 0x18, HDA_BDL);
    qtest_writel(s, HDA_STREAM + 0x1c, 0);

    hda_verb(s, 2, 0x20011);                                /* format */
    hda_verb(s, 2, 0x70610);                                /* stream 1 */
    qtest_writel(s, HDA_STREAM, 1 << 20 | 1 << 1);          /* run */
    return s;
}

static uint32_t hda_position(QTestState *s)
{
    return qtest_readl(s, HDA_STREAM + 4);
}

/* Let the time go on, and return how far the position got. */
static uint32_t hda_step(QTestState *s, int ms)
{
    uint32_t start = hda_position(s);

    qtest_clock_step(s, ms * 1000000LL);
    return (hda_position(s) - start) & (HDA_DATA_SIZE - 1);
}

static void assert_ms(uint32_t bytes, double from, double to)
{
    g_assert_cmpfloat((double)bytes / BYTES_PER_MS, >=, from);
    g_assert_cmpfloat((double)bytes / BYTES_PER_MS, <=, to);
}

static void test_clock(void)
{
    QTestState *s = hda_play();

    /* From the start on it moves as the time does, not faster or slower. */
    for (int i = 0; i < 100; i++) {
        assert_ms(hda_step(s, 10), 8.9, 11.1);
    }
    for (int i = 0; i < 10; i++) {
        assert_ms(hda_step(s, 200), 198.7, 201.3);
    }
    qtest_quit(s);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    if (qtest_has_machine("pc")) {
        qtest_add_func("/intel-hda/ich6", ich6_test);
        qtest_add_func("/intel-hda/clock", test_clock);
    }
    if (qtest_has_machine("q35")) {
        qtest_add_func("/intel-hda/ich9", ich9_test);
        qtest_add_func("/intel-hda/fuzz/issue542", test_issue542_ich6);
    }
    return g_test_run();
}
