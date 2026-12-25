/*
 * QTest testcase for the Screamer sound chip of the Power Macs
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest-single.h"
#include "qobject/qdict.h"
#include "hw/ppc/mac_dbdma.h"

/* Offsets in the Mac I/O chip */
#define HEATHROW_EVENTS_LOW 0x20
#define HEATHROW_CLEAR_LOW  0x28
#define HEATHROW_LEVELS_LOW 0x2c
#define DBDMA_TX            (0x8000 + (0x10 << DBDMA_CHANNEL_SHIFT))
#define DBDMA_RX            (0x8000 + (0x12 << DBDMA_CHANNEL_SHIFT))
#define SCREAMER            0x14000

#define SND_CTRL            (SCREAMER + 0x00)
#define CODEC_CTRL          (SCREAMER + 0x10)
#define CODEC_STAT          (SCREAMER + 0x20)
#define BYTE_SWAP           (SCREAMER + 0x40)
#define FRAME_CNT           (SCREAMER + 0x50)

#define MACIO_BASE          0x80800000
#define PROGRAM             0x100000
#define SAMPLES             0x200000

#define MS                  1000000
#define FRAME_SIZE          4
#define RATE                44100

typedef struct TestMachine {
    const char *name;
    uint32_t config_addr;
    uint32_t config_data;
    bool type0_config;      /* slots are selected by one bit each */
    bool old_world;
} TestMachine;

static const TestMachine machines[] = {
    { "g3beige", 0xfec00000, 0xfee00000, false, true },
    { "mac99", 0xf2800000, 0xf2c00000, true, false },
};

/* All registers are little-endian, and so are the DBDMA commands */
static uint32_t io_read(uint32_t reg)
{
    return bswap32(readl(MACIO_BASE + reg));
}

static void io_write(uint32_t reg, uint32_t val)
{
    writel(MACIO_BASE + reg, bswap32(val));
}

static void codec_write(int reg, int val)
{
    io_write(CODEC_CTRL, reg << 12 | val);
}

static uint32_t config_select(const TestMachine *m, int slot, int reg)
{
    uint32_t addr = m->type0_config ? 1u << slot | reg
                                    : 1u << 31 | slot << 11 | reg;

    writel(m->config_addr, bswap32(addr));
    /* UniNorth takes bit 2 from the address of the data */
    return m->config_data + (m->type0_config ? reg & 4 : 0);
}

static void map_macio(const TestMachine *m)
{
    for (int slot = 11; slot < 32; slot++) {
        uint32_t id = bswap32(readl(config_select(m, slot, 0)));

        /* Heathrow and KeyLargo */
        if (id == 0x0010106b || id == 0x0022106b) {
            writel(config_select(m, slot, 0x10), bswap32(MACIO_BASE));
            writel(config_select(m, slot, 0x04), bswap32(0x6));
            return;
        }
    }
    g_assert_not_reached();
}

static void start(const TestMachine *m, const char *args)
{
    /* The mac99 of ppc64 has a G5 and another host bridge by default */
    global_qtest = qtest_initf("-M %s -cpu %s %s", m->name,
                               m->type0_config ? "7400" : "750", args);
}

static void put_cmd(int index, uint16_t cmd, uint16_t count, uint32_t addr,
                    int target)
{
    struct dbdma_cmd c = {
        .req_count = cpu_to_le16(count),
        .command = cpu_to_le16(cmd),
        .phy_addr = cpu_to_le32(addr),
        .cmd_dep = cpu_to_le32(PROGRAM + target * sizeof(c)),
    };

    memwrite(PROGRAM + index * sizeof(c), &c, sizeof(c));
}

static void get_cmd(int index, struct dbdma_cmd *c)
{
    memread(PROGRAM + index * sizeof(*c), c, sizeof(*c));
}

static void run_program(uint32_t channel)
{
    io_write(channel + DBDMA_CMDPTR_LO * 4, PROGRAM);
    io_write(channel + DBDMA_CONTROL * 4, (RUN | WAKE) << 16 | RUN | WAKE);
}

static void stop_program(uint32_t channel)
{
    io_write(channel + DBDMA_CONTROL * 4,
             (uint32_t)(RUN | PAUSE | FLUSH | WAKE) << 16);
}

static bool channel_active(uint32_t channel)
{
    return io_read(channel + DBDMA_STATUS * 4) & ACTIVE;
}

static void step(int ms)
{
    while (ms--) {
        clock_step(MS);
    }
}

/* Number the frames, with a different byte in each position */
static void put_samples(int frames)
{
    g_autofree uint8_t *buf = g_malloc(frames * FRAME_SIZE);

    for (int i = 0; i < frames; i++) {
        stw_be_p(buf + i * FRAME_SIZE, 0x1000 + i);
        stw_be_p(buf + i * FRAME_SIZE + 2, 0x4000 + i);
    }
    memwrite(SAMPLES, buf, frames * FRAME_SIZE);
}

/* A ring of @n periods that ends with a branch, as Linux builds it */
static void put_ring(int n, int frames)
{
    for (int i = 0; i < n; i++) {
        put_cmd(i, OUTPUT_MORE | INTR_ALWAYS, frames * FRAME_SIZE,
                SAMPLES + i * frames * FRAME_SIZE, 0);
    }
    put_cmd(n, DBDMA_NOP | BR_ALWAYS, 0, 0, 0);
}

static void test_registers(const void *opaque)
{
    const TestMachine *m = opaque;

    start(m, "");
    map_macio(m);

    /* Crystal, revision 3, valid */
    g_assert_cmphex(io_read(CODEC_STAT), ==, 0x403100);

    for (int i = 0; i < 7; i++) {
        codec_write(i, 0x100 + (i << 4));
    }
    for (int i = 0; i < 7; i++) {
        codec_write(7, i << 1 | 1);
        g_assert_cmphex(io_read(CODEC_STAT), ==, 0x100 + (i << 4));
    }
    /* The bits above the number do not matter */
    codec_write(7, 0x30 | 5 << 1 | 1);
    g_assert_cmphex(io_read(CODEC_STAT), ==, 0x150);

    qtest_end();
}

static void test_rate(const void *opaque)
{
    const TestMachine *m = opaque;
    const int rates[] = {
        44100, 29400, 22050, 17640, 14700, 11025, 8820, 7350
    };

    start(m, "");
    map_macio(m);
    put_samples(4096);
    put_ring(4, 1024);

    for (int i = 0; i < ARRAY_SIZE(rates); i++) {
        uint32_t frames;

        io_write(SND_CTRL, i << 8);
        frames = io_read(FRAME_CNT);
        run_program(DBDMA_TX);
        step(1000);
        g_assert_true(channel_active(DBDMA_TX));
        frames = io_read(FRAME_CNT) - frames;
        stop_program(DBDMA_TX);
        /* It starts with what fits in the FIFO, 128 frames */
        g_assert_cmpint(frames, >=, rates[i]);
        g_assert_cmpint(frames, <=, rates[i] + 256);
    }

    /* Mac OS X counts from 0 each time it starts to play */
    g_assert_cmpint(io_read(FRAME_CNT), >, 0);
    io_write(FRAME_CNT, 0);
    g_assert_cmpint(io_read(FRAME_CNT), ==, 0);

    qtest_end();
}

static void test_interrupts(const void *opaque)
{
    const TestMachine *m = opaque;

    start(m, "");
    map_macio(m);
    io_write(HEATHROW_CLEAR_LOW, UINT32_MAX);

    put_cmd(0, OUTPUT_LAST | INTR_ALWAYS, 64 * FRAME_SIZE, SAMPLES, 0);
    put_cmd(1, DBDMA_STOP, 0, 0, 0);
    run_program(DBDMA_TX);
    step(10);
    g_assert_cmphex(io_read(HEATHROW_EVENTS_LOW) & 0x300, ==, 0x100);
    g_assert_cmphex(io_read(HEATHROW_LEVELS_LOW) & 0x300, ==, 0);
    io_write(HEATHROW_CLEAR_LOW, UINT32_MAX);

    put_cmd(0, INPUT_LAST | INTR_ALWAYS, 64 * FRAME_SIZE, SAMPLES, 0);
    run_program(DBDMA_RX);
    step(10);
    g_assert_cmphex(io_read(HEATHROW_EVENTS_LOW) & 0x300, ==, 0x200);

    qtest_end();
}

static void test_empty_commands(const void *opaque)
{
    const TestMachine *m = opaque;
    const uint32_t channels[] = { DBDMA_TX, DBDMA_RX };
    const int n = 20000;

    start(m, "");
    map_macio(m);
    put_samples(16);

    for (int i = 0; i < ARRAY_SIZE(channels); i++) {
        /* A loop of one */
        put_cmd(0, (i ? INPUT_MORE : OUTPUT_MORE) | BR_ALWAYS, 0, SAMPLES, 0);
        run_program(channels[i]);
        step(20);
        g_assert_true(channel_active(channels[i]));
        stop_program(channels[i]);
        step(1);
        g_assert_false(channel_active(channels[i]));
    }

    /* And a long line of short ones */
    for (int i = 0; i < n; i++) {
        put_cmd(i, OUTPUT_MORE, FRAME_SIZE, SAMPLES, 0);
    }
    put_cmd(n, DBDMA_STOP, 0, 0, 0);
    run_program(DBDMA_TX);
    step(n * 1000 / RATE + 10);
    g_assert_false(channel_active(DBDMA_TX));
    g_assert_cmpint(io_read(FRAME_CNT), ==, n);

    qtest_end();
}

static void test_capture(const void *opaque)
{
    const TestMachine *m = opaque;
    struct dbdma_cmd c;

    start(m, "");
    map_macio(m);
    put_samples(1024);
    put_cmd(0, INPUT_LAST, 441 * FRAME_SIZE, SAMPLES, 0);
    put_cmd(1, DBDMA_STOP, 0, 0, 0);

    run_program(DBDMA_RX);
    step(8);
    g_assert_true(channel_active(DBDMA_RX));
    get_cmd(0, &c);
    g_assert_cmpint(c.xfer_status, ==, 0);

    step(4);
    g_assert_false(channel_active(DBDMA_RX));
    get_cmd(0, &c);
    g_assert_cmpint(c.res_count, ==, 0);
    g_assert_cmphex(le16_to_cpu(c.xfer_status) & (RUN | ACTIVE), ==,
                    RUN | ACTIVE);
    g_assert_cmphex(readl(SAMPLES), ==, 0);
    g_assert_cmphex(readl(SAMPLES + 440 * FRAME_SIZE), ==, 0);
    g_assert_cmphex(readl(SAMPLES + 441 * FRAME_SIZE), !=, 0);

    /* A command that is stopped reports its state, but only once */
    put_cmd(0, INPUT_LAST, 441 * FRAME_SIZE, SAMPLES, 0);
    run_program(DBDMA_RX);
    step(5);
    stop_program(DBDMA_RX);
    get_cmd(0, &c);
    g_assert_cmphex(le16_to_cpu(c.xfer_status) & (RUN | ACTIVE), ==,
                    RUN | ACTIVE);
    put_cmd(0, INPUT_LAST, 441 * FRAME_SIZE, SAMPLES, 0);
    stop_program(DBDMA_RX);
    get_cmd(0, &c);
    g_assert_cmpint(c.xfer_status, ==, 0);
    g_assert_cmpint(c.res_count, ==, 0);

    qtest_end();
}

static void quit_and_wait(void)
{
    qtest_qmp_assert_success(global_qtest, "{ 'execute': 'quit' }");
    qtest_set_expected_status(global_qtest, 0);
    qtest_wait_qemu(global_qtest);
    qtest_end();
}

/* Play frames and return where they start in the file, after some silence */
static const uint8_t *find_sound(const char *wav, gsize len)
{
    g_assert_cmpint(len, >, 44);
    for (const char *p = wav + 44; p + FRAME_SIZE <= wav + len;
         p += FRAME_SIZE) {
        if (ldl_he_p(p)) {
            return (const uint8_t *)p;
        }
    }
    g_assert_not_reached();
}

static void test_sound(const void *opaque)
{
    const TestMachine *m = opaque;
    const int frames = 2048;

    /* As it comes, byte swap set, right channel off, muted */
    for (int variant = 0; variant < 4; variant++) {
        g_autofree char *path = NULL;
        g_autofree char *args = NULL;
        g_autofree char *wav = NULL;
        const uint8_t *p;
        gsize len;
        bool swap = variant == 1 && m->old_world;
        int fd = g_file_open_tmp("screamer-XXXXXX.wav", &path, NULL);

        g_assert_cmpint(fd, >=, 0);
        close(fd);
        args = g_strdup_printf("-audiodev wav,id=a,path=%s,out.frequency=%d "
                               "-machine audiodev=a", path, RATE);
        start(m, args);
        map_macio(m);
        put_samples(frames);
        put_cmd(0, OUTPUT_LAST, frames * FRAME_SIZE, SAMPLES, 0);
        put_cmd(1, DBDMA_STOP, 0, 0, 0);

        io_write(BYTE_SWAP, variant == 1);
        codec_write(4, variant == 2 ? 0xf : 0);
        codec_write(1, variant == 3 ? 0x80 : 0);
        run_program(DBDMA_TX);
        step(200);
        g_assert_false(channel_active(DBDMA_TX));
        quit_and_wait();

        g_assert_true(g_file_get_contents(path, &wav, &len, NULL));
        unlink(path);

        if (variant == 3) {
            for (gsize i = 44; i < len; i++) {
                g_assert_cmpint(wav[i], ==, 0);
            }
            continue;
        }

        p = find_sound(wav, len);
        g_assert_cmpint((const uint8_t *)wav + len - p, >=,
                        frames * FRAME_SIZE);
        for (int i = 0; i < frames; i++, p += FRAME_SIZE) {
            int16_t left = 0x1000 + i, right = 0x4000 + i;

            if (swap) {
                left = bswap16(left);
                right = bswap16(right);
            }
            if (variant == 2) {
                right = 0;
            }
            /* Full volume is 240 of 255 */
            g_assert_cmpint(abs(lduw_le_p(p) - (uint16_t)(left * 240 / 255)),
                            <=, 1);
            g_assert_cmpint(abs(lduw_le_p(p + 2) -
                                (uint16_t)(right * 240 / 255)), <=, 1);
        }
    }
}

static void test_migration(const void *opaque)
{
    const TestMachine *m = opaque;
    g_autofree char *path = NULL;
    g_autofree char *uri = NULL;
    g_autofree char *incoming = NULL;
    uint32_t before, after;
    QDict *rsp;
    int fd = g_file_open_tmp("screamer-XXXXXX.mig", &path, NULL);

    g_assert_cmpint(fd, >=, 0);
    close(fd);
    uri = g_strdup_printf("file:%s", path);
    incoming = g_strdup_printf("-incoming %s", uri);

    start(m, "");
    map_macio(m);
    put_samples(4096);
    put_ring(4, 1024);
    io_write(SND_CTRL, 2 << 8);
    codec_write(4, 0x123);
    run_program(DBDMA_TX);
    step(100);
    before = io_read(FRAME_CNT);
    g_assert_cmpint(before, >, 2000);

    qtest_qmp_assert_success(global_qtest,
                             "{ 'execute': 'migrate', 'arguments':"
                             "  { 'uri': %s } }", uri);
    do {
        const char *status;

        g_usleep(10000);
        rsp = qtest_qmp_assert_success_ref(global_qtest,
                                           "{ 'execute': 'query-migrate' }");
        status = qdict_get_str(rsp, "status");
        g_assert_cmpstr(status, !=, "failed");
        if (g_str_equal(status, "completed")) {
            qobject_unref(rsp);
            break;
        }
        qobject_unref(rsp);
    } while (true);
    qtest_end();

    start(m, incoming);
    qtest_qmp_eventwait(global_qtest, "RESUME");
    unlink(path);

    g_assert_cmphex(io_read(SND_CTRL), ==, 2 << 8);
    codec_write(7, 4 << 1 | 1);
    g_assert_cmphex(io_read(CODEC_STAT), ==, 0x123);

    /* The clock of qtest does not migrate: get to where it was */
    step(100);

    /* The sound goes on, at the same rate */
    after = io_read(FRAME_CNT);
    g_assert_cmpint(after - before, <, 1024);
    step(1000);
    g_assert_true(channel_active(DBDMA_TX));
    after = io_read(FRAME_CNT) - after;
    g_assert_cmpint(abs((int)after - 22050), <, 1024);

    qtest_end();
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    for (int i = 0; i < ARRAY_SIZE(machines); i++) {
        const TestMachine *m = &machines[i];
        const struct { const char *name; GTestDataFunc fn; } tests[] = {
            { "registers", test_registers },
            { "rate", test_rate },
            { "empty-commands", test_empty_commands },
            { "capture", test_capture },
            { "sound", test_sound },
            { "migration", test_migration },
        };

        if (!qtest_has_machine(m->name)) {
            continue;
        }
        for (int t = 0; t < ARRAY_SIZE(tests); t++) {
            g_autofree char *path = g_strdup_printf("/screamer/%s/%s", m->name,
                                                    tests[t].name);
            qtest_add_data_func(path, m, tests[t].fn);
        }
        if (m->old_world) {
            qtest_add_data_func("/screamer/g3beige/interrupts", m,
                                test_interrupts);
        }
    }

    return g_test_run();
}
