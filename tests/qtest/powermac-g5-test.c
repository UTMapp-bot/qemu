/*
 * QTest for the devices of the Power Mac G5
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qemu/bswap.h"

/* HyperTransport, with the mac-io behind the bridge in slot 3 */
#define HT_CONFIG           0xf2000000
#define HT_BRIDGE           (HT_CONFIG + (3 << 11))
#define MACIO_CONFIG        (HT_CONFIG + 0x01000000 + (1 << 16) + (7 << 11))
#define MACIO               0x80000000
#define FCR1                (MACIO + 0x3c)
#define DBDMA(channel)      (MACIO + 0x8000 + (channel) * 0x80)
#define I2S                 (MACIO + 0x10000)
#define I2C                 (MACIO + 0x18000)
#define OPENPIC             (MACIO + 0x40000)
#define DART                0xf8033000

#define DBDMA_CONTROL       0x00
#define DBDMA_STATUS        0x04
#define DBDMA_CMDPTR        0x0c
#define DBDMA_WAIT_SEL      0x18
#define DBDMA_RUN           0x8000
#define DBDMA_ACTIVE        0x0400

#define I2C_MODE            0x00
#define I2C_CONTROL         0x10
#define I2C_STATUS          0x20
#define I2C_ISR             0x30
#define I2C_ADDR            0x50
#define I2C_SUBADDR         0x60
#define I2C_DATA            0x70

#define PIC_IVPR(source)    (OPENPIC + 0x10000 + (source) * 0x20)
#define PIC_IDR(source)     (OPENPIC + 0x10010 + (source) * 0x20)
#define PIC_CTPR(cpu)       (OPENPIC + 0x20080 + (cpu) * 0x1000)
#define PIC_IACK(cpu)       (OPENPIC + 0x200a0 + (cpu) * 0x1000)
#define PIC_EOI(cpu)        (OPENPIC + 0x200b0 + (cpu) * 0x1000)
#define PIC_SPVE            (OPENPIC + 0x10e0)
#define I2C_SOURCE          26
#define I2C_VECTOR          0x42

#define CODEC               (0x35 << 1)

#define PROGRAM             0x10000
#define SAMPLES             0x20000

#define NVRAM               0xfff04000
#define BANK_SIZE           0x2000

/* The guest is big-endian, and so are qtest's accesses */
static void write_le32(QTestState *s, uint32_t addr, uint32_t v)
{
    qtest_writel(s, addr, bswap32(v));
}

static uint32_t read_le32(QTestState *s, uint32_t addr)
{
    return bswap32(qtest_readl(s, addr));
}

static QTestState *start(const char *args)
{
    QTestState *s = qtest_initf("-M powermac7_3 -audio none %s", args);

    /* Bus 1 behind the bridge, with 16 MiB at 0x80000000 */
    write_le32(s, HT_BRIDGE + 0x18, 0x00010100);
    write_le32(s, HT_BRIDGE + 0x20, 0x80f08000);
    write_le32(s, HT_BRIDGE + 0x04, 6);
    g_assert_cmphex(read_le32(s, MACIO_CONFIG), ==, 0x0041106b);
    write_le32(s, MACIO_CONFIG + 0x10, MACIO);
    write_le32(s, MACIO_CONFIG + 0x04, 6);
    return s;
}

static void write_descriptor(QTestState *s, uint32_t addr, uint16_t command,
                             uint16_t len, uint32_t data, uint32_t dep)
{
    write_le32(s, addr, command << 16 | len);
    write_le32(s, addr + 4, data);
    write_le32(s, addr + 8, dep);
    write_le32(s, addr + 12, 0);
}

static void run_program(QTestState *s, int channel, uint32_t addr)
{
    write_le32(s, DBDMA(channel) + DBDMA_CONTROL, DBDMA_RUN << 16);
    write_le32(s, DBDMA(channel) + DBDMA_CMDPTR, addr);
    write_le32(s, DBDMA(channel) + DBDMA_CONTROL, DBDMA_RUN << 16 | DBDMA_RUN);
}

static bool is_active(QTestState *s, int channel)
{
    return read_le32(s, DBDMA(channel) + DBDMA_STATUS) & DBDMA_ACTIVE;
}

static void test_registers(void)
{
    QTestState *s = start("");

    /* None of these exist */
    for (int reg = 0x40; reg < 0x80; reg += 4) {
        write_le32(s, DBDMA(0) + reg, 0xffffffff);
        g_assert_cmphex(read_le32(s, DBDMA(0) + reg), ==, 0);
    }
    /* Nor do the timers behind these */
    for (int i = 0; i < 4; i++) {
        write_le32(s, OPENPIC + 0x1110 + i * 0x40, 100);
        write_le32(s, OPENPIC + 0x1110 + i * 0x40, 0x80000000);
    }
    qtest_clock_step(s, 1000000);
    /* A write to a bus address without a device */
    qtest_writel(s, HT_CONFIG + (20 << 11), 0);
    g_assert_cmphex(qtest_readl(s, HT_CONFIG + (20 << 11)), ==, 0xffffffff);
    qtest_quit(s);
}

/* A command that waits is done once, and goes on when a status bit changes */
static void test_wait(void)
{
    const uint32_t data = 0x7000;
    QTestState *s = start("");

    /* STORE_WORD, waiting while s0 is clear, another one and STOP */
    write_descriptor(s, PROGRAM, 0x4601, 4, data, 0x12345678);
    write_descriptor(s, PROGRAM + 16, 0x4600, 4, data + 4, 0x55555555);
    write_descriptor(s, PROGRAM + 32, 0x7000, 0, 0, 0);
    write_le32(s, DBDMA(0) + DBDMA_WAIT_SEL, 0x00010000);
    run_program(s, 0, PROGRAM);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(read_le32(s, data), ==, 0x12345678);
    write_le32(s, data, 1);
    qtest_clock_step(s, 1000);
    g_assert_true(is_active(s, 0));
    g_assert_cmphex(read_le32(s, data), ==, 1);
    g_assert_cmphex(read_le32(s, data + 4), ==, 0);
    g_assert_cmphex(read_le32(s, PROGRAM + 12), ==, 0);

    write_le32(s, DBDMA(0) + DBDMA_CONTROL, 0x00010001);
    qtest_clock_step(s, 1000);
    g_assert_false(is_active(s, 0));
    g_assert_cmphex(read_le32(s, data), ==, 1);
    g_assert_cmphex(read_le32(s, data + 4), ==, 0x55555555);
    g_assert_cmphex(read_le32(s, PROGRAM + 12) >> 16, ==, 0x8401);

    /* Stopped while it waits, and started again */
    write_le32(s, DBDMA(0) + DBDMA_CONTROL, 0x80010000);
    write_le32(s, data + 4, 0);
    run_program(s, 0, PROGRAM);
    qtest_clock_step(s, 1000);
    g_assert_true(is_active(s, 0));
    write_le32(s, DBDMA(0) + DBDMA_CONTROL, DBDMA_RUN << 16);
    g_assert_false(is_active(s, 0));
    write_le32(s, DBDMA(0) + DBDMA_WAIT_SEL, 0);
    run_program(s, 0, PROGRAM + 16);
    qtest_clock_step(s, 1000);
    g_assert_false(is_active(s, 0));
    g_assert_cmphex(read_le32(s, data + 4), ==, 0x55555555);
    qtest_quit(s);
}

/* DBDMA goes through the IOMMU */
static void test_dart(void)
{
    const uint32_t table = 0x40000, bus = 0x5000, phys = 0x7000;
    QTestState *s = start("");

    /* STORE_WORD to bus and STOP, in a page which is mapped 1:1 */
    write_descriptor(s, PROGRAM, 0x4600, 4, bus + 8, 0x12345678);
    write_descriptor(s, PROGRAM + 16, 0x7000, 0, 0, 0);
    qtest_writel(s, table + (PROGRAM >> 12) * 4, 0x80000000 | PROGRAM >> 12);
    qtest_writel(s, table + (bus >> 12) * 4, 0x80000000 | phys >> 12);
    qtest_writel(s, DART, table | 0x200 | 1);

    run_program(s, 0, PROGRAM);
    qtest_clock_step(s, 1000);
    g_assert_false(is_active(s, 0));
    g_assert_cmphex(read_le32(s, phys + 8), ==, 0x12345678);
    g_assert_cmphex(read_le32(s, bus + 8), ==, 0);

    /* Not mapped, and beyond the end of the table */
    write_descriptor(s, PROGRAM, 0x4600, 4, bus + 0x1008, 0x55555555);
    write_descriptor(s, PROGRAM + 16, 0x4600, 4, 0x700008, 0x55555555);
    write_descriptor(s, PROGRAM + 32, 0x7000, 0, 0, 0);
    run_program(s, 0, PROGRAM);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(read_le32(s, bus + 0x1008), ==, 0);
    g_assert_cmphex(read_le32(s, 0x700008), ==, 0);
    g_assert_cmphex(qtest_readl(s, DART + 0x10), ==, 0x700);

    /* The table itself outside of RAM */
    qtest_writel(s, DART, 0xf8000000 | 0x200 | 1);
    run_program(s, 0, PROGRAM);
    qtest_clock_step(s, 1000);
    qtest_quit(s);
}

static void i2c_wait(QTestState *s, uint8_t isr)
{
    qtest_clock_step(s, 200000);
    g_assert_cmphex(qtest_readb(s, I2C + I2C_ISR) & isr, ==, isr);
}

static void i2c_ack(QTestState *s, uint8_t isr)
{
    qtest_writeb(s, I2C + I2C_ISR, isr);
}

static void i2c_start(QTestState *s, uint8_t mode, uint8_t addr, uint8_t sub)
{
    qtest_writeb(s, I2C + I2C_ISR, 0xff);
    qtest_writeb(s, I2C + I2C_MODE, mode);
    qtest_writeb(s, I2C + I2C_ADDR, addr);
    qtest_writeb(s, I2C + I2C_SUBADDR, sub);
    qtest_writeb(s, I2C + I2C_CONTROL, 2);
    i2c_wait(s, 2);
}

static void test_i2c(void)
{
    static const uint8_t volume[6] = { 1, 2, 3, 4, 5, 6 };
    QTestState *s = start("");

    i2c_start(s, 0x08, CODEC, 4);
    g_assert_cmphex(qtest_readb(s, I2C + I2C_STATUS) & 2, ==, 2);
    qtest_writeb(s, I2C + I2C_DATA, volume[0]);
    i2c_ack(s, 2);
    for (int i = 1; i < 6; i++) {
        i2c_wait(s, 1);
        /* In this order, like Mac OS X */
        qtest_writeb(s, I2C + I2C_DATA, volume[i]);
        i2c_ack(s, 1);
        g_assert_cmphex(qtest_readb(s, I2C + I2C_ISR), ==, 0);
    }
    i2c_wait(s, 1);
    qtest_writeb(s, I2C + I2C_CONTROL, 4);
    i2c_wait(s, 4);

    /* Read it back, and go on for longer than any register is */
    i2c_start(s, 0x0c, CODEC | 1, 4);
    qtest_writeb(s, I2C + I2C_CONTROL, 3);
    i2c_ack(s, 2);
    for (int i = 0; i < 600; i++) {
        i2c_wait(s, 1);
        g_assert_cmphex(qtest_readb(s, I2C + I2C_DATA), ==,
                        i < 6 ? volume[i] : 0);
        i2c_ack(s, 1);
    }
    qtest_writeb(s, I2C + I2C_CONTROL, 4);
    i2c_wait(s, 4);

    /* No device: the controller stops by itself */
    i2c_start(s, 0x08, 0x40, 0);
    g_assert_cmphex(qtest_readb(s, I2C + I2C_STATUS) & 2, ==, 0);
    i2c_wait(s, 4);
    qtest_quit(s);
}

/* An interrupt with several destinations goes to one of them, each in turn */
static void test_interrupt(void)
{
    QTestState *s = start("-smp 4");
    int count[4] = { 0 };

    write_le32(s, PIC_SPVE, 0xff);
    write_le32(s, PIC_IVPR(I2C_SOURCE), 1 << 22 | 8 << 16 | I2C_VECTOR);
    write_le32(s, PIC_IDR(I2C_SOURCE), 0xf);
    for (int cpu = 0; cpu < 4; cpu++) {
        write_le32(s, PIC_CTPR(cpu), 0);
    }
    qtest_writeb(s, I2C + 0x40, 0x0f);

    for (int i = 0; i < 8; i++) {
        int taken = -1;

        /* No device answers, which gives two interrupt bits */
        i2c_start(s, 0x08, 0x40, 0);
        for (int cpu = 0; cpu < 4; cpu++) {
            if (read_le32(s, PIC_IACK(cpu)) == I2C_VECTOR) {
                g_assert_cmpint(taken, ==, -1);
                taken = cpu;
            }
        }
        g_assert_cmpint(taken, >=, 0);
        count[taken]++;

        /* Clearing one of the bits leaves the interrupt with this CPU */
        i2c_ack(s, 2);
        write_le32(s, PIC_EOI(taken), 0);
        for (int cpu = 0; cpu < 4; cpu++) {
            g_assert_cmphex(read_le32(s, PIC_IACK(cpu)), ==,
                            cpu == taken ? I2C_VECTOR : 0xff);
        }
        i2c_ack(s, 4);
        write_le32(s, PIC_EOI(taken), 0);
        for (int cpu = 0; cpu < 4; cpu++) {
            g_assert_cmphex(read_le32(s, PIC_IACK(cpu)), ==, 0xff);
        }
    }
    for (int cpu = 0; cpu < 4; cpu++) {
        g_assert_cmpint(count[cpu], ==, 2);
    }
    qtest_quit(s);
}

static void test_sound(void)
{
    QTestState *s = start("");
    uint32_t frames;

    /* 45.1584 MHz, 8 and 2: 44.1 kHz; 16 bits */
    write_le32(s, FCR1, 0x3400);
    write_le32(s, I2S + 0x10, 1u << 30 | 3 << 24 | 0 << 20);
    write_le32(s, I2S + 0x60, 0);

    /* OUTPUT_MORE with an interrupt, and STOP: 4096 frames take 93 ms */
    write_descriptor(s, PROGRAM, 0x0030, 0x4000, SAMPLES, 0);
    write_descriptor(s, PROGRAM + 16, 0x7000, 0, 0, 0);
    write_le32(s, I2S + 0x40, 0);
    run_program(s, 0, PROGRAM);
    for (int i = 0; i < 80; i++) {
        qtest_clock_step(s, 1000000);
    }
    g_assert_true(is_active(s, 0));
    frames = read_le32(s, I2S + 0x40);
    g_assert_cmpint(frames, >, 3000);
    g_assert_cmpint(frames, <, 3700);
    for (int i = 0; i < 20; i++) {
        qtest_clock_step(s, 1000000);
    }
    g_assert_false(is_active(s, 0));
    g_assert_cmpint(read_le32(s, I2S + 0x40), ==, 4096);

    /* A program that never ends and has no samples must not take all time */
    write_descriptor(s, PROGRAM, 0x000c, 0, SAMPLES, PROGRAM);
    run_program(s, 0, PROGRAM);
    write_descriptor(s, PROGRAM + 0x100, 0x200c, 0, SAMPLES, PROGRAM + 0x100);
    run_program(s, 2, PROGRAM + 0x100);
    for (int i = 0; i < 20; i++) {
        qtest_clock_step(s, 1000000);
    }
    g_assert_true(is_active(s, 0));

    /* A reset in the middle of it */
    qtest_system_reset(s);
    qtest_clock_step(s, 10000000);
    qtest_quit(s);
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

static bool has_variable(const uint8_t *bank, const char *var)
{
    const char *p = (const char *)bank + 0x30;

    g_assert_cmphex(bank[0], ==, 0x5a);
    g_assert_cmphex((uint32_t)ldl_be_p(bank + 16), ==,
                    adler32(bank + 20, BANK_SIZE - 20));
    g_assert_cmpstr((const char *)bank + 0x24, ==, "common");
    for (; *p; p += strlen(p) + 1) {
        if (!strcmp(p, var)) {
            return true;
        }
    }
    return false;
}

static void flash_write(QTestState *s, int bank, const uint8_t *data)
{
    uint32_t base = NVRAM + bank * BANK_SIZE;

    qtest_writeb(s, base, 0x20);
    qtest_writeb(s, base, 0xd0);
    g_assert_cmphex(qtest_readb(s, base), ==, 0x80);
    qtest_writeb(s, base, 0xff);
    g_assert_cmphex(qtest_readb(s, base + 100), ==, 0xff);
    for (int i = 0; i < BANK_SIZE; i++) {
        qtest_writeb(s, base + i, 0x40);
        qtest_writeb(s, base + i, data[i]);
    }
    qtest_writeb(s, base, 0xff);
}

static void test_nvram(void)
{
    g_autofree char *file = NULL, *args = NULL;
    uint8_t erased[2 * BANK_SIZE], bank[BANK_SIZE];
    GError *err = NULL;
    QTestState *s;
    int fd = g_file_open_tmp("nvram-XXXXXX", &file, &err);

    g_assert_no_error(err);
    close(fd);
    memset(erased, 0xff, sizeof(erased));
    g_file_set_contents(file, (char *)erased, sizeof(erased), &err);
    g_assert_no_error(err);
    args = g_strdup_printf("-drive if=mtd,format=raw,file=%s "
                           "-prom-env boot-args=-v -prom-env a=1", file);

    /* It starts with a new bank */
    s = start(args);
    qtest_memread(s, NVRAM, bank, sizeof(bank));
    g_assert_cmpint(ldl_be_p(bank + 20), ==, 1);
    g_assert_true(has_variable(bank, "boot-args=-v"));
    g_assert_true(has_variable(bank, "a=1"));

    /* The guest writes the other one, which lasts longer than a reset */
    memcpy(bank + 0x30, "boot-args=-s\0a=2\0b=3\0", 22);
    stl_be_p(bank + 20, 2);
    stl_be_p(bank + 16, adler32(bank + 20, sizeof(bank) - 20));
    flash_write(s, 1, bank);
    qtest_system_reset(s);
    qtest_memread(s, NVRAM + BANK_SIZE, bank, sizeof(bank));
    g_assert_true(has_variable(bank, "boot-args=-s"));
    qtest_quit(s);

    /* The next start leaves it alone */
    s = start(args);
    qtest_memread(s, NVRAM + BANK_SIZE, bank, sizeof(bank));
    g_assert_cmpint(ldl_be_p(bank + 20), ==, 2);
    g_assert_true(has_variable(bank, "boot-args=-s"));
    g_assert_true(has_variable(bank, "a=2"));
    g_assert_true(has_variable(bank, "b=3"));
    qtest_quit(s);
    unlink(file);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/powermac-g5/registers", test_registers);
    qtest_add_func("/powermac-g5/wait", test_wait);
    qtest_add_func("/powermac-g5/dart", test_dart);
    qtest_add_func("/powermac-g5/i2c", test_i2c);
    qtest_add_func("/powermac-g5/interrupt", test_interrupt);
    qtest_add_func("/powermac-g5/sound", test_sound);
    qtest_add_func("/powermac-g5/nvram", test_nvram);

    return g_test_run();
}
