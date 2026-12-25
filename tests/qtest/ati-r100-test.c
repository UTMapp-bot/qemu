/*
 * QTest for the Radeon R100 model of ati-vga
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "libqos/pci-pc.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/units.h"
#include "hw/pci/pci_regs.h"
#include "../../hw/display/ati_regs.h"

#define VRAM_SIZE       (16 * MiB)
#define VRAM_ADDR       0xd0000000      /* for the engines */
#define AGP_ADDR        0xe0000000

/* Guest memory for the test */
#define RING_ADDR       (16 * MiB)
#define RING_DWORDS     (1 << 16)
#define RING_SIZE_LOG2  15              /* in units of 8 bytes */
#define IB_ADDR         (20 * MiB)
#define IB_MAX_DWORDS   (1 << 20)
#define DATA_ADDR       (32 * MiB)

#define PACKET0(reg, n) ((((n) - 1) << 16) | ((reg) >> 2))
#define PACKET3(op, n)  (0xc0000000 | (((n) - 1) << 16) | ((op) << 8))
#define ONE_REG         BIT(15)

/* 32 bpp, solid brush, PATCOPY or SRCCOPY with offsets from registers */
#define GMC_COMMON      (BIT(0) | BIT(1) | 0xd0 | (6 << 8) | (3 << 12) | BIT(30))
#define GMC_FILL        (GMC_COMMON | 0xf00000)
#define GMC_COPY        (GMC_COMMON | 0xcc0000 | (2 << 24))

typedef struct Card {
    QTestState *qts;
    QPCIBus *bus;
    QPCIDevice *dev;
    QPCIBar vram;
    QPCIBar regs;
    unsigned int wptr;
} Card;

static uint32_t reg_read(Card *c, uint32_t reg)
{
    return qpci_io_readl(c->dev, c->regs, reg);
}

static void reg_write(Card *c, uint32_t reg, uint32_t value)
{
    qpci_io_writel(c->dev, c->regs, reg, value);
}

static uint32_t vram_read(Card *c, uint32_t offset)
{
    return qpci_io_readl(c->dev, c->vram, offset);
}

static void vram_write(Card *c, uint32_t offset, uint32_t value)
{
    qpci_io_writel(c->dev, c->vram, offset, value);
}

static void card_start(Card *c)
{
    memset(c, 0, sizeof(*c));
    c->qts = qtest_init("-M pc -m 64 -vga none "
                        "-device ati-vga,model=r100,vgamem_mb=16,addr=4.0");
    c->bus = qpci_new_pc(c->qts, NULL);
    c->dev = qpci_device_find(c->bus, QPCI_DEVFN(4, 0));
    g_assert_nonnull(c->dev);
    qpci_device_enable(c->dev);
    c->vram = qpci_iomap(c->dev, 0, NULL);
    c->regs = qpci_iomap(c->dev, 2, NULL);

    reg_write(c, MC_FB_LOCATION, 0xd0ffd000);
    reg_write(c, CP_RB_CNTL, RING_SIZE_LOG2 | RB_NO_UPDATE);
    reg_write(c, CP_RB_BASE, RING_ADDR);
    reg_write(c, DEFAULT_SC_BOTTOM_RIGHT, 0x1fff1fff);
}

static void card_stop(Card *c)
{
    g_free(c->dev);
    qpci_free_pc(c->bus);
    qtest_quit(c->qts);
}

static bool card_is_idle(Card *c)
{
    return !(reg_read(c, RBBM_STATUS) & GUI_ACTIVE);
}

/* The engine goes on from a timer when it has a lot to do */
static void card_wait(Card *c)
{
    for (int i = 0; !card_is_idle(c); i++) {
        g_assert_cmpint(i, <, 100000);
        qtest_clock_step(c->qts, 1000000);
    }
}

static void write_dwords(Card *c, uint32_t addr, const uint32_t *d,
                         unsigned int n)
{
    g_autofree uint32_t *data = g_new(uint32_t, n);

    for (unsigned int i = 0; i < n; i++) {
        data[i] = cpu_to_le32(d[i]);
    }
    qtest_memwrite(c->qts, addr, data, n * 4);
}

static void ring_submit(Card *c, const uint32_t *d, unsigned int n)
{
    unsigned int first = MIN(n, RING_DWORDS - c->wptr);

    write_dwords(c, RING_ADDR + c->wptr * 4, d, first);
    if (n > first) {
        write_dwords(c, RING_ADDR, d + first, n - first);
    }
    c->wptr = (c->wptr + n) % RING_DWORDS;
    reg_write(c, CP_RB_WPTR, c->wptr);
}

static uint32_t pitch_offset(uint32_t pitch, uint32_t addr)
{
    return pitch / 64 << 22 | addr >> 10;
}

static void test_registers(void)
{
    Card c;

    card_start(&c);
    g_assert_cmphex(qpci_config_readw(c.dev, 2), ==, 0x5144);

    /* Registers without a function keep their value, also single bytes of it */
    reg_write(&c, 0x1c14, 0x12345678);
    qpci_io_writeb(c.dev, c.regs, 0x1c15, 0xab);
    g_assert_cmphex(reg_read(&c, 0x1c14), ==, 0x1234ab78);
    g_assert_cmphex(qpci_io_readw(c.dev, c.regs, 0x1c16), ==, 0x1234);

    /* Indexed access */
    reg_write(&c, MM_INDEX, 0x1c14);
    g_assert_cmphex(reg_read(&c, MM_DATA), ==, 0x1234ab78);
    reg_write(&c, MM_DATA, 0x55aa55aa);
    g_assert_cmphex(reg_read(&c, 0x1c14), ==, 0x55aa55aa);
    reg_write(&c, MM_INDEX, 0x3ffc);
    reg_write(&c, MM_DATA, 1);
    reg_write(&c, MM_INDEX, 0x7ffffffc);
    reg_write(&c, MM_DATA, 1);
    g_assert_cmphex(reg_read(&c, MM_DATA), ==, 0);
    reg_write(&c, MM_INDEX, 0x80000010);
    reg_write(&c, MM_DATA, 0xdeadbeef);
    g_assert_cmphex(vram_read(&c, 0x10), ==, 0xdeadbeef);

    /* PLL */
    reg_write(&c, CLOCK_CNTL_INDEX, 0x05 | PLL_WR_EN);
    reg_write(&c, CLOCK_CNTL_DATA, 0x1234);
    reg_write(&c, CLOCK_CNTL_INDEX, 0x05);
    g_assert_cmphex(reg_read(&c, CLOCK_CNTL_DATA), ==, 0x1234);

    /* The engines are idle and clean, whatever the guest waits for */
    reg_write(&c, WAIT_UNTIL, 0);
    g_assert_cmphex(reg_read(&c, WAIT_UNTIL), ==,
                    WAIT_2D_IDLECLEAN | WAIT_3D_IDLECLEAN);

    /* The plane mask lets everything through until somebody sets it */
    g_assert_cmphex(reg_read(&c, 0x1d84), ==, 0xffffffff);

    /* Both apertures show the same memory */
    g_assert_cmphex(reg_read(&c, CONFIG_APER_SIZE), ==, VRAM_SIZE);
    vram_write(&c, VRAM_SIZE + 0x20, 0xcafe);
    g_assert_cmphex(vram_read(&c, 0x20), ==, 0xcafe);

    qtest_system_reset(c.qts);
    card_stop(&c);
}

static void test_ring(void)
{
    uint32_t packets[] = {
        BIT(31),                                /* type 2: nothing */
        PACKET0(SCRATCH_REG0, 2), 1, 2,
        BIT(30) | (0x15e8 / 4) << 11 | 0x15ec / 4, 4, 3,
        PACKET3(0x10, 2), 0, 0,
        PACKET0(SCRATCH_REG0, 3) | ONE_REG, 5, 6, 7,
    };
    uint32_t rptr;
    Card c;

    card_start(&c);
    ring_submit(&c, packets, ARRAY_SIZE(packets));
    g_assert_cmphex(reg_read(&c, SCRATCH_REG0), ==, 7);
    g_assert_cmphex(reg_read(&c, SCRATCH_REG0 + 4), ==, 2);
    g_assert_cmphex(reg_read(&c, SCRATCH_REG0 + 8), ==, 3);
    g_assert_cmphex(reg_read(&c, SCRATCH_REG0 + 12), ==, 4);
    g_assert_cmpint(reg_read(&c, CP_RB_RPTR), ==, ARRAY_SIZE(packets));

    /* The end of the ring in the middle of a packet, and the pointer copies */
    c.wptr = RING_DWORDS - 2;
    reg_write(&c, CP_RB_RPTR_WR, c.wptr);
    reg_write(&c, CP_RB_CNTL, RING_SIZE_LOG2);
    reg_write(&c, CP_RB_RPTR_ADDR, DATA_ADDR);
    reg_write(&c, SCRATCH_ADDR, DATA_ADDR + 32);
    reg_write(&c, SCRATCH_UMSK, 2);
    packets[1] = PACKET0(SCRATCH_REG0, 3);
    packets[2] = 0x11;
    packets[3] = 0x22;
    packets[4] = 0x33;
    ring_submit(&c, packets + 1, 4);
    g_assert_cmphex(reg_read(&c, SCRATCH_REG0 + 8), ==, 0x33);
    qtest_memread(c.qts, DATA_ADDR, &rptr, 4);
    g_assert_cmpint(le32_to_cpu(rptr), ==, 2);
    g_assert_cmphex(qtest_readl(c.qts, DATA_ADDR + 32), ==, 0);
    g_assert_cmphex(qtest_readl(c.qts, DATA_ADDR + 36), ==, 0x22);

    /* Nothing happens until a packet is complete */
    packets[2] = 0x44;
    write_dwords(&c, RING_ADDR + c.wptr * 4, packets + 1, 4);
    reg_write(&c, CP_RB_WPTR, c.wptr + 2);
    g_assert_cmphex(reg_read(&c, SCRATCH_REG0), ==, 0x11);
    reg_write(&c, CP_RB_WPTR, c.wptr + 4);
    g_assert_cmphex(reg_read(&c, SCRATCH_REG0), ==, 0x44);

    card_stop(&c);
}

/* Drivers have the command stream raise an interrupt after what they wait for */
static void test_interrupt(void)
{
    static const uint32_t packets[] = {
        PACKET0(SCRATCH_REG0, 1), 1, PACKET0(GEN_INT_STATUS, 1), SW_INT_FIRE,
    };
    Card c;

    card_start(&c);
    reg_write(&c, GEN_INT_CNTL, SW_INT_TEST);
    ring_submit(&c, packets, ARRAY_SIZE(packets));
    g_assert_cmphex(reg_read(&c, SCRATCH_REG0), ==, 1);
    g_assert_cmphex(reg_read(&c, GEN_INT_STATUS), ==, SW_INT_TEST);
    g_assert_true(qpci_config_readw(c.dev, PCI_STATUS) & PCI_STATUS_INTERRUPT);
    reg_write(&c, GEN_INT_STATUS, SW_INT_TEST);
    g_assert_cmphex(reg_read(&c, GEN_INT_STATUS), ==, 0);
    g_assert_false(qpci_config_readw(c.dev, PCI_STATUS) & PCI_STATUS_INTERRUPT);
    card_stop(&c);
}

static void run_ib(Card *c, unsigned int dwords)
{
    uint32_t packets[] = { PACKET0(CP_IB_BASE, 2), IB_ADDR, dwords };

    ring_submit(c, packets, ARRAY_SIZE(packets));
}

static void test_indirect_buffer(void)
{
    static const uint32_t nested[] = {
        PACKET0(SCRATCH_REG0, 1), 1,
        PACKET0(CP_IB_BASE, 2), IB_ADDR, 7,
        PACKET0(SCRATCH_REG0 + 4, 1), 2,
    };
    static const uint32_t cut_off[] = {
        PACKET0(SCRATCH_REG0, 1), 3,
        PACKET0(SCRATCH_REG0 + 4, 4), 4,
    };
    Card c;

    card_start(&c);
    /* One that runs itself again */
    write_dwords(&c, IB_ADDR, nested, ARRAY_SIZE(nested));
    run_ib(&c, ARRAY_SIZE(nested));
    card_wait(&c);
    g_assert_cmphex(reg_read(&c, SCRATCH_REG0), ==, 1);

    write_dwords(&c, IB_ADDR, cut_off, ARRAY_SIZE(cut_off));
    run_ib(&c, ARRAY_SIZE(cut_off));
    card_wait(&c);
    g_assert_cmphex(reg_read(&c, SCRATCH_REG0), ==, 3);

    /* Not in memory, too large, and in the registers of the card */
    reg_write(&c, CP_IB_BASE, 0xfffffff0);
    reg_write(&c, CP_IB_BUFSZ, 0x1000);
    card_wait(&c);
    reg_write(&c, CP_IB_BUFSZ, 0x7fffff);
    card_wait(&c);
    reg_write(&c, CP_IB_BASE, qpci_config_readl(c.dev, PCI_BASE_ADDRESS_2));
    reg_write(&c, CP_IB_BUFSZ, 0x400);
    card_wait(&c);

    card_stop(&c);
}

/* Packets which write to the registers that run packets */
static void test_recursion(void)
{
    static const uint32_t packets[] = {
        PACKET0(CP_RB_WPTR, 1), 2,
        PACKET0(CP_RB_RPTR_WR, 1), 0,
        PACKET0(CP_CSQ_APER_PRIMARY, 2), PACKET0(CP_CSQ_APER_PRIMARY, 1), 0,
        PACKET0(SCRATCH_REG0, 1), 9,
    };
    uint32_t regs;
    Card c;

    card_start(&c);
    for (int i = 0; i < ARRAY_SIZE(packets); i++) {
        reg_write(&c, CP_CSQ_APER_PRIMARY, packets[i]);
    }
    card_wait(&c);
    g_assert_cmphex(reg_read(&c, SCRATCH_REG0), ==, 9);

    /* A write of a scratch register to the register itself */
    regs = qpci_config_readl(c.dev, PCI_BASE_ADDRESS_2) & ~15;
    reg_write(&c, SCRATCH_ADDR, regs + SCRATCH_REG0);
    reg_write(&c, SCRATCH_UMSK, 0x3f);
    reg_write(&c, SCRATCH_REG0, 1);
    card_wait(&c);

    card_stop(&c);
}

static void test_fill_and_copy(void)
{
    uint32_t packets[] = {
        /* 10x5 at 3,2 */
        PACKET3(0x9a, 6), GMC_FILL, pitch_offset(256, VRAM_ADDR),
        pitch_offset(256, VRAM_ADDR), 0x11223344, 3 << 16 | 2, 10 << 16 | 5,
        /* to 4,3, which overlaps */
        PACKET3(0x9b, 7), GMC_COPY, pitch_offset(256, VRAM_ADDR),
        pitch_offset(256, VRAM_ADDR), 0, 3 << 16 | 2, 4 << 16 | 3,
        10 << 16 | 5,
    };
    Card c;

    card_start(&c);
    reg_write(&c, DP_CNTL, DST_X_LEFT_TO_RIGHT | DST_Y_TOP_TO_BOTTOM);
    for (int i = 0; i < 64 * 16; i++) {
        vram_write(&c, i * 4, i);
    }
    ring_submit(&c, packets, 7);
    card_wait(&c);
    for (int y = 0; y < 16; y++) {
        for (int x = 0; x < 64; x++) {
            bool inside = x >= 3 && x < 13 && y >= 2 && y < 7;

            g_assert_cmphex(vram_read(&c, (y * 64 + x) * 4), ==,
                            inside ? 0x11223344 : y * 64 + x);
        }
    }

    for (int i = 0; i < 64 * 16; i++) {
        vram_write(&c, i * 4, i);
    }
    ring_submit(&c, packets + 7, 8);
    card_wait(&c);
    for (int y = 0; y < 16; y++) {
        for (int x = 0; x < 64; x++) {
            bool inside = x >= 4 && x < 14 && y >= 3 && y < 8;

            g_assert_cmphex(vram_read(&c, (y * 64 + x) * 4), ==,
                            y * 64 + x - (inside ? 65 : 0));
        }
    }
    card_stop(&c);
}

/*
 * With the swap of a big endian guest the VRAM has the bytes as the CPU wrote
 * them, and system memory has those of the chip.
 */
static void test_byte_order(void)
{
    uint32_t packets[] = {
        PACKET3(0x9a, 6), GMC_FILL, pitch_offset(256, VRAM_ADDR),
        pitch_offset(256, VRAM_ADDR), 0x11223344, 0, 1 << 16 | 1,
        /* VRAM to VRAM, and to memory */
        PACKET3(0x9b, 7), GMC_COPY, pitch_offset(256, VRAM_ADDR),
        pitch_offset(256, VRAM_ADDR + 0x1000), 0, 0, 0, 1 << 16 | 1,
        PACKET3(0x9b, 7), GMC_COPY, pitch_offset(256, VRAM_ADDR),
        pitch_offset(256, AGP_ADDR + DATA_ADDR), 0, 0, 0, 1 << 16 | 1,
    };
    Card c;

    card_start(&c);
    reg_write(&c, MC_AGP_LOCATION, 0xe3ffe000);
    reg_write(&c, DP_CNTL, DST_X_LEFT_TO_RIGHT | DST_Y_TOP_TO_BOTTOM);
    reg_write(&c, SURFACE_CNTL, 2 << SURF_AP0_SWP_SHIFT);
    ring_submit(&c, packets, ARRAY_SIZE(packets));
    card_wait(&c);
    g_assert_cmphex(vram_read(&c, 0), ==, 0x44332211);
    g_assert_cmphex(vram_read(&c, 0x1000), ==, 0x44332211);
    g_assert_cmphex(qtest_readl(c.qts, DATA_ADDR), ==, 0x11223344);
    card_stop(&c);
}

/* Monochrome pixels from the ring, 3x2 of them */
static void test_host_data(void)
{
    static const struct {
        uint32_t source, data;
    } tests[] = {
        { 3 << 24, 0xa8 },              /* 101 010 */
        { 4 << 24, 0x40a0 },            /* rows start with a new byte */
    };
    Card c;

    card_start(&c);
    reg_write(&c, DP_CNTL, DST_X_LEFT_TO_RIGHT | DST_Y_TOP_TO_BOTTOM);
    for (int i = 0; i < ARRAY_SIZE(tests); i++) {
        uint32_t packet[] = {
            PACKET3(0x94, 9),
            (GMC_COMMON & ~(3 << 12)) | 0xf0 | 0xcc0000 | tests[i].source,
            pitch_offset(256, VRAM_ADDR), pitch_offset(256, VRAM_ADDR),
            7, 9, 0, 2 << 16 | 3, 1, tests[i].data,
        };

        ring_submit(&c, packet, ARRAY_SIZE(packet));
        card_wait(&c);
        for (int j = 0; j < 6; j++) {
            uint32_t offset = j / 3 * 256 + j % 3 * 4;

            g_assert_cmphex(vram_read(&c, offset), ==, j % 2 ? 9 : 7);
            vram_write(&c, offset, 0);
        }
    }
    card_stop(&c);
}

/* All raster operations, compared with their definition */
static void test_raster_operations(void)
{
    const uint32_t p = 0xf0f0f0f0, s = 0xcccccccc, d = 0xaaaaaaaa;
    Card c;

    card_start(&c);
    reg_write(&c, DP_CNTL, DST_X_LEFT_TO_RIGHT | DST_Y_TOP_TO_BOTTOM);
    for (int rop = 0; rop < 256; rop++) {
        uint32_t packet[] = {
            PACKET3(0x9b, 7), GMC_COMMON | rop << 16 | 2 << 24,
            pitch_offset(256, VRAM_ADDR + 0x1000), pitch_offset(256, VRAM_ADDR),
            p, 0, 0, 1 << 16 | 1,
        };

        vram_write(&c, 0x1000, s);
        vram_write(&c, 0, d);
        ring_submit(&c, packet, ARRAY_SIZE(packet));
        card_wait(&c);
        g_assert_cmphex(vram_read(&c, 0), ==, rop * 0x01010101U);
    }
    card_stop(&c);
}

/* Rectangles that are not in the VRAM, or only in part */
static void test_2d_bounds(void)
{
    static const uint32_t offsets[] = {
        0, 0x1000, VRAM_SIZE - 0x1000, VRAM_SIZE - 0x400, VRAM_SIZE,
        0x7ffffc00, 0xfffffc00, VRAM_ADDR, VRAM_ADDR + VRAM_SIZE - 0x400,
        VRAM_ADDR + VRAM_SIZE,
    };
    static const uint32_t pitches[] = { 0, 64, 256, 0x3fc0 };
    static const uint32_t positions[] = { 0, 1, 0x3f, 0x1fff, 0x3fff };
    static const uint32_t sizes[] = { 0, 1, 0x100, 0x3fff };
    static const uint32_t datatypes[] = { 0, 2, 3, 5, 6 };
    static const uint32_t rops[] = { 0xf0, 0xcc, 0x5a, 0x66 };
    GRand *rand = g_rand_new_with_seed(1);
    Card c;

    card_start(&c);
#define PICK(array) array[g_rand_int_range(rand, 0, ARRAY_SIZE(array))]
    for (int i = 0; i < 4000; i++) {
        uint32_t gmc = PICK(rops) << 16 | PICK(datatypes) << 8 |
                       g_rand_int_range(rand, 0, 16) << 4 |
                       g_rand_int_range(rand, 0, 4) << 12 |
                       g_rand_int_range(rand, 2, 5) << 24 | 3 |
                       g_rand_int_range(rand, 0, 2) << 30;

        reg_write(&c, DP_CNTL, g_rand_int_range(rand, 0, 4));
        reg_write(&c, DP_GUI_MASTER_CNTL, gmc);
        reg_write(&c, SRC_OFFSET, PICK(offsets));
        reg_write(&c, SRC_PITCH, PICK(pitches));
        reg_write(&c, DST_OFFSET, PICK(offsets));
        reg_write(&c, DST_PITCH, PICK(pitches));
        reg_write(&c, SRC_X_Y, PICK(positions) << 16 | PICK(positions));
        reg_write(&c, DST_X_Y, PICK(positions) << 16 | PICK(positions));
        reg_write(&c, CLR_CMP_CNTL, g_rand_int(rand) & 0x03000707);
        reg_write(&c, DP_WRITE_MASK, g_rand_boolean(rand) ? 0xff00ff00 : ~0U);
        reg_write(&c, DST_WIDTH_HEIGHT, PICK(sizes) << 16 | PICK(sizes));
        for (int j = 0; j < 8; j++) {
            reg_write(&c, HOST_DATA0 + j * 4, g_rand_int(rand));
        }
    }
#undef PICK
    g_rand_free(rand);
    card_wait(&c);
    card_stop(&c);
}

/* QEMU must not be busy for as long as the guest wants the engine to be */
static void test_long_queue(void)
{
    const unsigned int rects = 0x1ff0;
    const unsigned int n = 4 + 2 * rects;
    g_autofree uint32_t *packet = g_new0(uint32_t, n);
    int64_t start, longest = 0;
    unsigned int dwords = 0;
    Card c;

    card_start(&c);
    reg_write(&c, DP_CNTL, DST_X_LEFT_TO_RIGHT | DST_Y_TOP_TO_BOTTOM);
    packet[0] = PACKET3(0x9a, n - 1);
    packet[1] = GMC_FILL & ~BIT(0);
    packet[2] = pitch_offset(8192, VRAM_ADDR);
    packet[3] = 0x12345678;
    for (unsigned int i = 0; i < rects; i++) {
        packet[5 + 2 * i] = 2048 << 16 | 2048;
    }
    while (dwords + n <= IB_MAX_DWORDS) {
        write_dwords(&c, IB_ADDR + dwords * 4, packet, n);
        dwords += n;
    }
    /* This is several terabytes of memory to fill */
    run_ib(&c, dwords);
    g_assert_false(card_is_idle(&c));
    for (int i = 0; i < 20; i++) {
        start = g_get_monotonic_time();
        qtest_clock_step(c.qts, 1000000);
        qtest_qmp_assert_success(c.qts, "{ 'execute': 'query-status' }");
        longest = MAX(longest, g_get_monotonic_time() - start);
    }
    g_assert_cmpint(longest, <, 2 * G_USEC_PER_SEC);
    g_assert_false(card_is_idle(&c));

    /* The guest can stop it */
    reg_write(&c, GEN_RESET_CNTL, SOFT_RESET_GUI);
    g_assert_true(card_is_idle(&c));
    card_stop(&c);
}

/* Any packet with any contents */
static void test_random_packets(void)
{
    static const uint8_t ops[] = {
        0x10, 0x23, 0x25, 0x28, 0x29, 0x2a, 0x2f, 0x32, 0x33,
        0x91, 0x92, 0x94, 0x9a, 0x9b, 0x9c, 0x9f,
    };
    GRand *rand = g_rand_new_with_seed(2);
    uint32_t packet[80];
    Card c;

    card_start(&c);
    for (int i = 0; i < 4000; i++) {
        unsigned int n = g_rand_int_range(rand, 1, ARRAY_SIZE(packet) - 1);

        for (int j = 1; j <= n; j++) {
            /* Small numbers and addresses are more likely to do something */
            switch (g_rand_int_range(rand, 0, 4)) {
            case 0:
                packet[j] = g_rand_int(rand);
                break;
            case 1:
                packet[j] = VRAM_ADDR + g_rand_int_range(rand, 0, VRAM_SIZE);
                break;
            case 2:
                packet[j] = g_rand_int_range(rand, 0, 64) << 16 |
                            g_rand_int_range(rand, 0, 64);
                break;
            default:
                packet[j] = 1U << g_rand_int_range(rand, 0, 32);
                break;
            }
        }
        if (g_rand_boolean(rand)) {
            packet[0] = PACKET3(ops[g_rand_int_range(rand, 0,
                                                     ARRAY_SIZE(ops))], n);
        } else {
            /* The registers of the engines, not where the ring is */
            packet[0] = PACKET0(g_rand_int_range(rand, 0x1400 / 4, 0x2300 / 4) *
                                4, n);
        }
        ring_submit(&c, packet, n + 1);
        card_wait(&c);
    }
    g_rand_free(rand);
    card_stop(&c);
}

static uint32_t float_bits(float f)
{
    union {
        float f;
        uint32_t u;
    } v = { .f = f };

    return v.u;
}

#define VTX(x, y) float_bits(x), float_bits(y)

/* The registers for a 64x32 buffer at the start of the VRAM */
static void setup_3d(Card *c)
{
    reg_write(c, 0x1c38, BIT(12));                      /* PP_CNTL: 1 stage */
    reg_write(c, 0x1c3c, 6 << 10);                      /* RB3D_CNTL */
    reg_write(c, 0x1c40, VRAM_ADDR);                    /* RB3D_COLOROFFSET */
    reg_write(c, 0x1c44, 31 << 16 | 63);                /* RE_WIDTH_HEIGHT */
    reg_write(c, 0x1c48, 64);                           /* RB3D_COLORPITCH */
    reg_write(c, 0x1c4c, 3 << 1 | 3 << 3 | 2 << 8);     /* SE_CNTL */
    reg_write(c, 0x1c50, BIT(0) | BIT(1));              /* SE_COORD_FMT */
    reg_write(c, 0x1c60, 4 << 10);                      /* the diffuse colour */
    reg_write(c, 0x1c64, 2 << 8);
    reg_write(c, 0x2140, BIT(8));                       /* TCL bypass */
}

static void draw_rectangle(Card *c)
{
    static const uint32_t packet[] = {
        /* Two triangles for 16,8 to 48,24, with a colour for each vertex */
        PACKET3(0x29, 20), BIT(3), 6 << 16 | 3 << 4 | 4,
        0, 0, 0xff804020, 0, 0, 0xff804020, 0, 0, 0xff804020,
        0, 0, 0xff804020, 0, 0, 0xff804020, 0, 0, 0xff804020,
    };
    static const float corners[6][2] = {
        { 16, 8 }, { 48, 8 }, { 48, 24 }, { 16, 8 }, { 48, 24 }, { 16, 24 },
    };
    uint32_t data[ARRAY_SIZE(packet)];

    memcpy(data, packet, sizeof(data));
    for (int i = 0; i < 6; i++) {
        data[3 + i * 3] = float_bits(corners[i][0]);
        data[4 + i * 3] = float_bits(corners[i][1]);
    }
    ring_submit(c, data, ARRAY_SIZE(data));
}

static bool has_3d(Card *c)
{
    setup_3d(c);
    draw_rectangle(c);
    card_wait(c);
    return vram_read(c, (16 * 64 + 32) * 4) == 0xff804020;
}

static void test_triangles(void)
{
    Card c;

    card_start(&c);
    for (int i = 0; i < 64 * 40; i++) {
        vram_write(&c, i * 4, i);
    }
    if (!has_3d(&c)) {
        g_test_skip("no OpenGL ES 3.0");
        card_stop(&c);
        return;
    }
    for (int y = 0; y < 40; y++) {
        for (int x = 0; x < 64; x++) {
            bool inside = x >= 16 && x < 48 && y >= 8 && y < 24;

            g_assert_cmphex(vram_read(&c, (y * 64 + x) * 4), ==,
                            inside ? 0xff804020 : y * 64 + x);
        }
    }

    /* The renderer has a copy, but the CPU can write as well */
    vram_write(&c, 0, 0x01020304);
    g_assert_true(has_3d(&c));
    g_assert_cmphex(vram_read(&c, 0), ==, 0x01020304);
    card_stop(&c);
}

/* Textures of any size that the registers can describe */
/*
 * Draws of a triangle each, which the renderer can join. They have a vertex too
 * many, which must not become a part of the next one.
 */
static void test_single_triangles(void)
{
    static const uint8_t corners[2][3][2] = {
        { { 0, 0 }, { 8, 0 }, { 8, 8 } }, { { 0, 0 }, { 8, 8 }, { 0, 8 } },
    };
    const unsigned int rounds = 20, cells = 8 * 4, dwords = 15;
    g_autofree uint32_t *data = g_new(uint32_t, rounds * cells * 2 * dwords);
    uint32_t *p = data;
    Card c;

    card_start(&c);
    if (!has_3d(&c)) {
        g_test_skip("no OpenGL ES 3.0");
        card_stop(&c);
        return;
    }
    for (unsigned int i = 0; i < rounds * cells * 2; i++) {
        unsigned int cell = i / 2 % cells;

        *p++ = PACKET3(0x29, 14);
        *p++ = BIT(3);
        *p++ = 4 << 16 | 3 << 4 | 4;
        for (int j = 0; j < 4; j++) {
            const uint8_t *corner = corners[i % 2][j % 3];

            *p++ = float_bits(cell % 8 * 8 + corner[0]);
            *p++ = float_bits(cell / 8 * 8 + corner[1]);
            *p++ = 0xff000000 | (i / 2 / cells) << 8 | cell;
        }
    }
    ring_submit(&c, data, p - data);
    card_wait(&c);
    for (int y = 0; y < 32; y++) {
        for (int x = 0; x < 64; x++) {
            g_assert_cmphex(vram_read(&c, (y * 64 + x) * 4), ==,
                            0xff000000 | (rounds - 1) << 8 | (y / 8 * 8 + x / 8));
        }
    }
    card_stop(&c);
}

static void test_texture_bounds(void)
{
    uint32_t packet[] = {
        PACKET3(0x29, 14), BIT(7), 3 << 16 | 3 << 4 | 4,
        VTX(0, 0), VTX(0, 0), VTX(64, 0), VTX(1, 0), VTX(0, 32), VTX(0, 1),
    };
    static const uint32_t addrs[] = {
        VRAM_ADDR, VRAM_ADDR + VRAM_SIZE - 32, 0, DATA_ADDR, 0xffffffe0,
    };
    Card c;

    card_start(&c);
    if (!has_3d(&c)) {
        g_test_skip("no OpenGL ES 3.0");
        card_stop(&c);
        return;
    }
    reg_write(&c, 0x1c38, BIT(4) | BIT(12));
    reg_write(&c, 0x1c60, 10 << 10);                    /* the texture */
    for (int format = 0; format < 16; format++) {
        for (int log2 = 0; log2 < 16; log2++) {
            reg_write(&c, 0x1c54, 15 << 16 | 7 << 1);
            reg_write(&c, 0x1c58, format | log2 << 8 | log2 << 12);
            reg_write(&c, 0x1c5c, addrs[(format + log2) % ARRAY_SIZE(addrs)]);
            ring_submit(&c, packet, ARRAY_SIZE(packet));
            card_wait(&c);
        }
        /* not a power of 2, with a pitch that is too small */
        reg_write(&c, 0x1c58, format | BIT(7));
        reg_write(&c, 0x1d04, 0x07ff07ff);
        reg_write(&c, 0x1d08, 0);
        reg_write(&c, 0x1c5c, VRAM_ADDR + VRAM_SIZE - 32);
        ring_submit(&c, packet, ARRAY_SIZE(packet));
        card_wait(&c);
    }
    card_stop(&c);
}

/*
 * The way in which the driver of Mac OS draws a bitmap: a rectangle with a
 * texture whose coordinates are in texels, and with the plane mask, which the
 * driver never writes
 */
static void test_bitmap(void)
{
    const uint32_t packet[] = {
        PACKET3(0x29, 14), BIT(7), 3 << 16 | 3 << 4 | 8,
        VTX(22, 4), VTX(15, 0), VTX(6, 4), VTX(0, 0), VTX(6, 12), VTX(0, 7),
    };
    const uint32_t bitmap = 0x10000;
    Card c;

    card_start(&c);
    if (!has_3d(&c)) {
        g_test_skip("no OpenGL ES 3.0");
        card_stop(&c);
        return;
    }
    for (int i = 0; i < 16 * 8; i++) {
        vram_write(&c, bitmap + i * 4, 0xff000000 | i);
    }
    reg_write(&c, 0x1c38, BIT(4) | BIT(12));
    /* plane mask and raster operation, which is a copy */
    reg_write(&c, 0x1c3c, 6 << 10 | BIT(1) | BIT(6));
    reg_write(&c, 0x1d80, 12 << 8);
    reg_write(&c, 0x1c50, BIT(0) | BIT(1) | BIT(8));
    reg_write(&c, 0x1c54, 2 << 23 | 2 << 27);           /* clamp */
    reg_write(&c, 0x1c58, 6 | BIT(7));                  /* ARGB8888 */
    reg_write(&c, 0x1c5c, VRAM_ADDR + bitmap);
    reg_write(&c, 0x1c60, 10 << 10);                    /* the texture */
    reg_write(&c, 0x1c64, 5 << 8);
    reg_write(&c, 0x1d04, 6 << 16 | 14);                /* the size less 1 */
    reg_write(&c, 0x1d08, 16 * 4 - 32);
    ring_submit(&c, packet, ARRAY_SIZE(packet));
    card_wait(&c);
    /* 15x7 texels cover 16x8 pixels */
    for (int y = 0; y < 8; y++) {
        for (int x = 0; x < 16; x++) {
            uint32_t s = (x + 0.5) * 15 / 16, t = (y + 0.5) * 7 / 8;

            g_assert_cmphex(vram_read(&c, ((y + 4) * 64 + x + 6) * 4), ==,
                            0xff000000 | (t * 16 + s));
        }
    }
    card_stop(&c);
}

/* Draws 4x4 texels to 16x16 pixels at the start of the buffer */
static void draw_texture(Card *c, uint32_t offset, uint32_t txformat)
{
    const uint32_t packet[] = {
        PACKET3(0x29, 14), BIT(7), 3 << 16 | 3 << 4 | 8,
        VTX(0, 0), VTX(0, 0), VTX(16, 0), VTX(1, 0), VTX(16, 16), VTX(1, 1),
    };

    reg_write(c, 0x1c38, BIT(4) | BIT(12));
    reg_write(c, 0x1c54, 0);                            /* no filter */
    reg_write(c, 0x1c58, txformat | 2 << 8 | 2 << 12);
    reg_write(c, 0x1c5c, VRAM_ADDR + offset);
    reg_write(c, 0x1c60, 10 << 10);                     /* the texture */
    reg_write(c, 0x1c64, 5 << 8);
    ring_submit(c, packet, ARRAY_SIZE(packet));
    card_wait(c);
}

/* Texels with an alpha of 0 are holes if ALPHA_MASK_ENABLE is set */
static void test_alpha_mask(void)
{
    const uint32_t texture = 0x10000, black = 0x55555555;
    Card c;

    card_start(&c);
    if (!has_3d(&c)) {
        g_test_skip("no OpenGL ES 3.0");
        card_stop(&c);
        return;
    }
    for (int i = 0; i < 16; i++) {
        vram_write(&c, texture + i * 4, (i & 1 ? 0xff000000 : 0) | 0x112233);
    }
    for (int mask = 0; mask < 2; mask++) {
        for (int in_map = 0; in_map < 2; in_map++) {
            for (int i = 0; i < 64 * 16; i++) {
                vram_write(&c, i * 4, black);
            }
            draw_texture(&c, texture, 6 | (mask ? BIT(28) : 0) |
                                      (in_map ? BIT(6) : 0));
            g_assert_cmphex(vram_read(&c, 0), ==,
                            mask ? black :
                            in_map ? 0x00112233 : 0xff112233);
            g_assert_cmphex(vram_read(&c, 4 * 4), ==, 0xff112233);
        }
    }
    card_stop(&c);
}

/* The two formats for video, with the order of their bytes in memory */
static void test_video(void)
{
    /* Y, U and V of red and blue */
    static const uint8_t red[] = { 81, 90, 240 }, blue[] = { 41, 240, 110 };
    const uint32_t texture = 0x10000;
    Card c;

    card_start(&c);
    if (!has_3d(&c)) {
        g_test_skip("no OpenGL ES 3.0");
        card_stop(&c);
        return;
    }
    for (int uyvy = 0; uyvy < 2; uyvy++) {
        for (int i = 0; i < 4 * 4; i++) {
            const uint8_t *p = i & 1 ? blue : red;

            /* 2 dwords for 4 texels, and rows are aligned to 16 bytes */
            vram_write(&c, texture + i * 4, uyvy ?
                       p[1] | p[0] << 8 | p[2] << 16 | p[0] << 24 :
                       p[0] | p[1] << 8 | p[0] << 16 | p[2] << 24);
        }
        draw_texture(&c, texture, uyvy ? 11 : 10);
        for (int x = 0; x < 16; x++) {
            uint32_t pixel = vram_read(&c, x * 4);

            g_assert_true(x < 8 ? (pixel >> 16 & 0xff) > 240 :
                                  (pixel >> 16 & 0xff) < 16);
            g_assert_true((pixel >> 8 & 0xff) < 16);
            g_assert_true(x < 8 ? (pixel & 0xff) < 16 : (pixel & 0xff) > 240);
        }
    }
    card_stop(&c);
}

/* The guest can give a part of one buffer to another one */
static void test_overlapping_buffers(void)
{
    const uint32_t fill[] = {
        PACKET3(0x9a, 6), GMC_FILL, pitch_offset(256, VRAM_ADDR),
        pitch_offset(256, VRAM_ADDR), 0xff010203, 0, 16 << 16 | 8,
    };
    Card c;

    card_start(&c);
    if (!has_3d(&c)) {
        g_test_skip("no OpenGL ES 3.0");
        card_stop(&c);
        return;
    }
    reg_write(&c, DP_CNTL, DST_X_LEFT_TO_RIGHT | DST_Y_TOP_TO_BOTTOM);
    /* One with 128 pixels in a row, then again the one with 64 */
    for (int i = 0; i < 4; i++) {
        reg_write(&c, 0x1c48, i & 1 ? 64 : 128);
        draw_rectangle(&c);
        ring_submit(&c, fill, ARRAY_SIZE(fill));
    }
    card_wait(&c);
    g_assert_cmphex(vram_read(&c, (7 * 64 + 15) * 4), ==, 0xff010203);
    g_assert_cmphex(vram_read(&c, (8 * 64 + 16) * 4), ==, 0xff804020);
    g_assert_cmphex(vram_read(&c, (8 * 128 + 47) * 4), ==, 0xff804020);
    card_stop(&c);
}

/* A buffer which is not in memory, but at the registers of the card */
static void test_buffer_at_registers(void)
{
    Card c;

    card_start(&c);
    if (!has_3d(&c)) {
        g_test_skip("no OpenGL ES 3.0");
        card_stop(&c);
        return;
    }
    /* The first pixel is GEN_INT_CNTL */
    reg_write(&c, 0x1c40, qpci_config_readl(c.dev, PCI_BASE_ADDRESS_2) - 0x800);
    draw_rectangle(&c);
    reg_write(&c, GEN_INT_CNTL, CRTC_VBLANK_INT);
    for (int i = 0; i < 10; i++) {
        qtest_clock_step(c.qts, 16700000);
        g_usleep(10000);
    }
    g_assert_cmphex(reg_read(&c, GEN_INT_CNTL), ==, CRTC_VBLANK_INT);
    reg_write(&c, 0x1c40, VRAM_ADDR);
    g_assert_true(has_3d(&c));
    card_stop(&c);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    if (!qtest_has_device("ati-vga")) {
        g_test_message("no ati-vga");
        return g_test_run();
    }
    qtest_add_func("/ati-r100/registers", test_registers);
    qtest_add_func("/ati-r100/cp/ring", test_ring);
    qtest_add_func("/ati-r100/cp/interrupt", test_interrupt);
    qtest_add_func("/ati-r100/cp/indirect-buffer", test_indirect_buffer);
    qtest_add_func("/ati-r100/cp/recursion", test_recursion);
    qtest_add_func("/ati-r100/cp/long-queue", test_long_queue);
    qtest_add_func("/ati-r100/cp/random", test_random_packets);
    qtest_add_func("/ati-r100/2d/fill-and-copy", test_fill_and_copy);
    qtest_add_func("/ati-r100/2d/byte-order", test_byte_order);
    qtest_add_func("/ati-r100/2d/host-data", test_host_data);
    qtest_add_func("/ati-r100/2d/rops", test_raster_operations);
    qtest_add_func("/ati-r100/2d/bounds", test_2d_bounds);
    qtest_add_func("/ati-r100/3d/triangles", test_triangles);
    qtest_add_func("/ati-r100/3d/single-triangles", test_single_triangles);
    qtest_add_func("/ati-r100/3d/texture-bounds", test_texture_bounds);
    qtest_add_func("/ati-r100/3d/bitmap", test_bitmap);
    qtest_add_func("/ati-r100/3d/alpha-mask", test_alpha_mask);
    qtest_add_func("/ati-r100/3d/video", test_video);
    qtest_add_func("/ati-r100/3d/overlapping-buffers",
                   test_overlapping_buffers);
    qtest_add_func("/ati-r100/3d/buffer-at-registers",
                   test_buffer_at_registers);

    return g_test_run();
}
