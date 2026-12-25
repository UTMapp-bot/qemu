/*
 * ATI Radeon 9700 tests
 *
 * The device is driven the way a driver does it: registers, a ring in system
 * memory, indirect buffers. What the reference renderer draws is compared with
 * what it should be; how each instruction and pixel operation works is the
 * business of tests/unit/test-r300.c.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/units.h"
#include "libqtest.h"
#include "libqos/pci-pc.h"
#include "hw/pci/pci_regs.h"
#include "../../hw/display/r300/r300_regs.h"
#include "../../hw/display/r300/r300_us.h"

#define RING        0x100000            /* in system memory */
#define RING_ORDER  12                  /* log2 of the size in quadwords */
#define RING_DWORDS (2u << RING_ORDER)
#define IB          0x180000
#define WRITEBACK   0x1f0000
#define TARGET      0x100000            /* in video memory */
#define W           64
#define H           64

typedef struct Card {
    QTestState *qts;
    QPCIBus *bus;
    QPCIDevice *dev;
    QPCIBar mem, mmio;
    uint32_t vram;                      /* card address of video memory */
    uint32_t wptr;
    uint32_t fence;
} Card;

static uint32_t rd(Card *c, uint32_t reg)
{
    return qpci_io_readl(c->dev, c->mmio, reg);
}

static void wr(Card *c, uint32_t reg, uint32_t val)
{
    qpci_io_writel(c->dev, c->mmio, reg, val);
}

static uint32_t vram_read(Card *c, uint32_t off)
{
    uint32_t v;

    qpci_memread(c->dev, c->mem, off, &v, 4);
    return le32_to_cpu(v);
}

static void card_start(Card *c, const char *extra)
{
    memset(c, 0, sizeof(*c));
    c->qts = qtest_initf("-M pc -m 64 -vga none -display none "
                         "-device ati-radeon-9700,vgamem_mb=64,addr=04.0,"
                         "renderer=software %s", extra);
    c->bus = qpci_new_pc(c->qts, NULL);
    c->dev = qpci_device_find(c->bus, QPCI_DEVFN(4, 0));
    g_assert_nonnull(c->dev);
    qpci_device_enable(c->dev);
    c->mem = qpci_iomap(c->dev, 0, NULL);
    c->mmio = qpci_iomap(c->dev, 2, NULL);

    /* video memory where the bus has it, system memory everywhere else */
    c->vram = rd(c, R_CONFIG_APER_0_BASE);
    wr(c, R_MC_FB_LOCATION, c->vram >> 16 |
                            ((c->vram + 64 * MiB - 1) & 0xffff0000));
    wr(c, R_SCRATCH_ADDR, WRITEBACK);
    wr(c, R_SCRATCH_UMSK, 0xff);
    wr(c, R_CP_RB_BASE, RING);
    wr(c, R_CP_RB_RPTR_ADDR, WRITEBACK + 0x40);
    wr(c, R_CP_RB_CNTL, RING_ORDER);
}

static void card_stop(Card *c)
{
    g_free(c->dev);
    qpci_free_pc(c->bus);
    qtest_quit(c->qts);
}

static void ring(Card *c, uint32_t val)
{
    qtest_writel(c->qts, RING + c->wptr * 4, val);
    c->wptr = (c->wptr + 1) % RING_DWORDS;
}

static void ring_reg(Card *c, uint32_t reg, uint32_t val)
{
    ring(c, reg / 4);
    ring(c, val);
}

/* Wait until the card has done everything in the ring, as drivers do. */
static void fence(Card *c)
{
    gint64 end = g_get_monotonic_time() + 60 * G_TIME_SPAN_SECOND;

    ring_reg(c, R_SCRATCH_REG0, ++c->fence);
    wr(c, R_CP_RB_WPTR, c->wptr);
    while (qtest_readl(c->qts, WRITEBACK) != c->fence) {
        g_assert_cmpint(g_get_monotonic_time(), <, end);
        g_usleep(100);
    }
}

static void wait_idle(Card *c)
{
    gint64 end = g_get_monotonic_time() + 60 * G_TIME_SPAN_SECOND;

    while (rd(c, R_RBBM_STATUS) & RBBM_GUI_ACTIVE) {
        g_assert_cmpint(g_get_monotonic_time(), <, end);
        g_usleep(100);
    }
}

/* ---- */

static void test_registers(void)
{
    Card c;

    card_start(&c, "");
    g_assert_cmphex(qpci_config_readw(c.dev, PCI_VENDOR_ID), ==, 0x1002);
    g_assert_cmphex(qpci_config_readw(c.dev, PCI_DEVICE_ID), ==, 0x4e44);
    g_assert_cmphex(rd(&c, R_CONFIG_MIRROR), ==, 0x4e441002);
    g_assert_cmphex(rd(&c, R_CONFIG_APER_SIZE), ==, 32 * MiB);
    g_assert_cmphex(rd(&c, R_RBBM_STATUS) & 0x7f, ==, 0x40);

    /* indirect access to registers and to video memory */
    wr(&c, R_MM_INDEX, R_SCRATCH_REG5);
    wr(&c, R_MM_DATA, 0x12345678);
    g_assert_cmphex(rd(&c, R_SCRATCH_REG5), ==, 0x12345678);
    wr(&c, R_MM_INDEX, 0x1000 | MM_APER);
    wr(&c, R_MM_DATA, 0xcafef00d);
    g_assert_cmphex(vram_read(&c, 0x1000), ==, 0xcafef00d);
    wr(&c, R_MM_INDEX, 0x7ffffffc | MM_APER);
    wr(&c, R_MM_DATA, 1);
    rd(&c, R_MM_DATA);
    card_stop(&c);
}

static void test_apertures(void)
{
    static const uint8_t in[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    uint8_t out[8];
    Card c;

    card_start(&c, "");
    /* the second aperture continues the first one ... */
    qpci_memwrite(c.dev, c.mem, 32 * MiB, in, 8);
    wr(&c, R_MM_INDEX, 32 * MiB | MM_APER);
    g_assert_cmphex(rd(&c, R_MM_DATA), ==, 0x04030201);
    /* ... or shows the same memory again */
    wr(&c, R_HOST_PATH_CNTL, 0);
    qpci_memwrite(c.dev, c.mem, 0, in, 8);
    qpci_memread(c.dev, c.mem, 32 * MiB, out, 8);
    g_assert_cmpmem(in, 8, out, 8);

    /* swap: 32 bits in the first one, 16 in the second */
    wr(&c, R_SURFACE_CNTL, 2 << SURF_AP0_SWP_SHIFT | 1 << SURF_AP1_SWP_SHIFT);
    qpci_memread(c.dev, c.mem, 0, out, 8);
    g_assert_cmpmem("\4\3\2\1\10\7\6\5", 8, out, 8);
    qpci_memread(c.dev, c.mem, 32 * MiB, out, 8);
    g_assert_cmpmem("\2\1\4\3\6\5\10\7", 8, out, 8);
    qpci_memwrite(c.dev, c.mem, 0, in, 8);
    qpci_memread(c.dev, c.mem, 0, out, 8);
    g_assert_cmpmem(in, 8, out, 8);
    wr(&c, R_MM_INDEX, 0 | MM_APER);
    g_assert_cmphex(rd(&c, R_MM_DATA), ==, 0x01020304);

    /* a surface has its own setting */
    wr(&c, R_SURFACE0_LOWER_BOUND, 4);
    wr(&c, R_SURFACE0_UPPER_BOUND, 7);
    wr(&c, R_SURFACE0_INFO, 0);
    qpci_memread(c.dev, c.mem, 0, out, 8);
    g_assert_cmpmem("\1\2\3\4\10\7\6\5", 8, out, 8);
    card_stop(&c);
}

static void test_ring(void)
{
    Card c;

    card_start(&c, "");
    for (int i = 0; i < 3; i++) {
        /* more than the ring holds, in total */
        for (int k = 0; k < RING_DWORDS / 2; k++) {
            ring(&c, 0x80000000);
        }
        fence(&c);
    }
    g_assert_cmphex(rd(&c, R_SCRATCH_REG0), ==, c.fence);
    wait_idle(&c);
    g_assert_cmphex(rd(&c, R_CP_RB_RPTR), ==, c.wptr);
    g_assert_cmphex(qtest_readl(c.qts, WRITEBACK + 0x40), ==, c.wptr);

    /* an indirect buffer; one that starts itself does not go on forever */
    qtest_writel(c.qts, IB, R_SCRATCH_REG5 / 4);
    qtest_writel(c.qts, IB + 4, 0xabcd);
    qtest_writel(c.qts, IB + 8, 1 << 16 | R_CP_IB_BASE / 4);
    qtest_writel(c.qts, IB + 12, IB);
    qtest_writel(c.qts, IB + 16, 5);
    ring(&c, 1 << 16 | R_CP_IB_BASE / 4);
    ring(&c, IB);
    ring(&c, 5);
    fence(&c);
    g_assert_cmphex(rd(&c, R_SCRATCH_REG5), ==, 0xabcd);

    /* a packet that is not complete waits for the rest */
    ring(&c, 1 << 16 | R_SCRATCH_REG0 / 4);
    ring(&c, 0x1111);
    wr(&c, R_CP_RB_WPTR, c.wptr);
    g_usleep(20000);
    g_assert_cmphex(rd(&c, R_SCRATCH_REG0), ==, c.fence);
    ring(&c, 0x2222);
    fence(&c);

    /* the software interrupt */
    wr(&c, R_GEN_INT_CNTL, INT_SW);
    ring_reg(&c, R_GEN_INT_STATUS, INT_SW_FIRE);
    fence(&c);
    g_assert_cmphex(rd(&c, R_GEN_INT_STATUS) & INT_SW, ==, INT_SW);
    wr(&c, R_GEN_INT_STATUS, INT_SW);
    g_assert_cmphex(rd(&c, R_GEN_INT_STATUS) & INT_SW, ==, 0);
    card_stop(&c);
}

#define GMC(rop, src, brush) \
    (GMC_SRC_PITCH_OFFSET_CNTL | GMC_DST_PITCH_OFFSET_CNTL | (brush) << 4 | \
     6 << 8 | SRC_COLOR << 12 | (rop) << 16 | (src) << 24 | GMC_WR_MSK_DIS)

static uint32_t pitch_offset(Card *c, uint32_t off)
{
    return (c->vram + off) >> 10 | (W * 4 / 64) << 22;
}

static void test_2d(void)
{
    uint32_t src = TARGET + 0x10000, po;
    Card c;

    card_start(&c, "");
    po = pitch_offset(&c, TARGET);
    /* PAINT_MULTI: fill two rectangles */
    ring(&c, 0xc0000000 | 7 << 16 | P3_CNTL_PAINT_MULTI << 8);
    ring(&c, GMC(0xf0, SRC_SOURCE_MEMORY, 13));
    ring(&c, po);
    ring(&c, po);
    ring(&c, 0xff112233);
    ring(&c, 0 << 16 | 0);
    ring(&c, W << 16 | H);
    ring(&c, 8 << 16 | 4);
    ring(&c, 2 << 16 | 1);
    fence(&c);
    g_assert_cmphex(vram_read(&c, TARGET), ==, 0xff112233);
    g_assert_cmphex(vram_read(&c, TARGET + (W * H - 1) * 4), ==, 0xff112233);
    g_assert_cmphex(vram_read(&c, TARGET + W * H * 4), ==, 0);

    /* BITBLT_MULTI: overlapping copy, one row down */
    for (int i = 0; i < W * 3; i++) {
        uint32_t v = cpu_to_le32(i);

        qpci_memwrite(c.dev, c.mem, src + i * 4, &v, 4);
    }
    ring(&c, 0xc0000000 | 5 << 16 | P3_CNTL_BITBLT_MULTI << 8);
    ring(&c, GMC(0xcc, SRC_SOURCE_MEMORY, 15));
    ring(&c, pitch_offset(&c, src));
    ring(&c, pitch_offset(&c, src));
    ring(&c, 0);
    ring(&c, 0 << 16 | 1);
    ring(&c, W << 16 | 3);
    fence(&c);
    g_assert_cmphex(vram_read(&c, src + W * 4), ==, 0);
    g_assert_cmphex(vram_read(&c, src + W * 4 * 3 + 4), ==, W * 2 + 1);

    /* source xor destination */
    ring(&c, 0xc0000000 | 5 << 16 | P3_CNTL_BITBLT_MULTI << 8);
    ring(&c, GMC(0x66, SRC_SOURCE_MEMORY, 15));
    ring(&c, pitch_offset(&c, src));
    ring(&c, po);
    ring(&c, 5 << 16 | 0);
    ring(&c, 5 << 16 | 0);
    ring(&c, 1 << 16 | 1);
    fence(&c);
    g_assert_cmphex(vram_read(&c, TARGET + 5 * 4), ==, 0xff112233 ^ 5);

    /* HOSTDATA_BLT: 3x2 pixels of 8 bits, rows without padding */
    ring(&c, 0xc0000000 | 8 << 16 | P3_CNTL_HOSTDATA_BLT << 8);
    ring(&c, (GMC(0xcc, SRC_SOURCE_HOST_DATA, 15) & ~0xf01u) | 2 << 8);
    ring(&c, po);
    ring(&c, 0);
    ring(&c, 0);
    ring(&c, 1 << 16 | 0);
    ring(&c, 2 << 16 | 3);
    ring(&c, 2);
    ring(&c, 0x04030201);
    ring(&c, 0x00000605);
    fence(&c);
    g_assert_cmphex(vram_read(&c, TARGET + W * 4) & 0xffffff, ==, 0x030201);
    g_assert_cmphex(vram_read(&c, TARGET + W * 4 * 2) & 0xffffff, ==, 0x060504);

    /* the last pixel of memory, and beyond */
    ring_reg(&c, R_DP_GUI_MASTER_CNTL, GMC(0xf0, SRC_SOURCE_MEMORY, 13));
    ring_reg(&c, R_DST_PITCH_OFFSET, pitch_offset(&c, 64 * MiB - 1024));
    ring_reg(&c, R_DP_BRUSH_FRGD_CLR, 0x55555555);
    ring_reg(&c, R_DST_Y_X, 0);
    ring_reg(&c, R_DST_HEIGHT_WIDTH, 0x3fff << 16 | 0x3fff);
    fence(&c);
    card_stop(&c);
}

/* A picture: temporary 0 starts as the colour, and is the result. */
static void setup_3d(Card *c)
{
    static const struct {
        uint32_t reg, val;
    } state[] = {
        /* two vectors of four floats per vertex, no vertex program */
        { R_VAP_CNTL_STATUS, VAP_PVS_BYPASS },
        { R_VAP_VTX_SIZE, 8 },
        { R_VAP_PROG_STREAM_CNTL_0, 3 | (3 | 1 << 8 | 1 << 13) << 16 },
        { R_VAP_PROG_STREAM_CNTL_EXT_0, 0xf688f688 },
        { R_VAP_OUTPUT_VTX_FMT_0, 1 | 1 << 1 },
        { R_VAP_VTE_CNTL, VTX_XY_FMT | VTX_Z_FMT },
        { R_GA_COLOR_CONTROL, 0xaaaa },
        { R_RS_INST_0, 1 << 14 },
        { R_US_CODE_ADDR_0 + 12, 0 },
        { R_US_ALU_RGB_ADDR_0, 7 << 26 },
        { R_US_ALU_ALPHA_ADDR_0, 1 << 24 },
        { R_US_ALU_RGB_INST_0, 0 | 21 << 7 | 20 << 14 },
        { R_US_ALU_ALPHA_INST_0, 9 | 17 << 7 | 16 << 14 },
        { R_US_OUT_FMT_0, 3 << 8 | 2 << 10 | 1 << 12 },
        { R_US_OUT_FMT_0 + 4, OF_UNUSED },
        { R_US_OUT_FMT_0 + 8, OF_UNUSED },
        { R_US_OUT_FMT_0 + 12, OF_UNUSED },
        { R_SC_CLIP_RULE, 0xffff },
        { R_SC_SCISSORS_TL, SC_COORD_OFFSET | SC_COORD_OFFSET << 13 },
        { R_SC_SCISSORS_BR, (SC_COORD_OFFSET + W - 1) |
                            (SC_COORD_OFFSET + H - 1) << 13 },
        { R_RB3D_COLORPITCH0, W | CF_ARGB8888 << 21 },
        { R_RB3D_COLOR_CHANNEL_MASK, 0xf },
    };

    for (int i = 0; i < ARRAY_SIZE(state); i++) {
        ring_reg(c, state[i].reg, state[i].val);
    }
    ring_reg(c, R_RB3D_COLOROFFSET0, c->vram + TARGET);
}

static void ring_float(Card *c, float f)
{
    uint32_t v;

    memcpy(&v, &f, 4);
    ring(c, v);
}

static void ring_rect(Card *c, float x0, float y0, float x1, float y1,
                      const float color[4])
{
    const float pos[4][2] = { { x0, y0 }, { x1, y0 }, { x1, y1 }, { x0, y1 } };

    ring(c, 0xc0000000 | 32 << 16 | P3_3D_DRAW_IMMD_2 << 8);
    ring(c, 13 | VF_WALK_VERTEX_EMBEDDED << 4 | 4 << 16);
    for (int i = 0; i < 4; i++) {
        ring_float(c, pos[i][0]);
        ring_float(c, pos[i][1]);
        ring_float(c, 0);
        ring_float(c, 1);
        for (int k = 0; k < 4; k++) {
            ring_float(c, color[k]);
        }
    }
}

static void test_3d(void)
{
    static const float orange[4] = { 1, 0.4, 0, 1 }, half[4] = { 0, 0, 1, 0.6 };
    Card c;

    card_start(&c, "");
    setup_3d(&c);
    ring_rect(&c, 0, 0, W, H, orange);
    /* src * alpha + dst * (1 - alpha) */
    ring_reg(&c, R_RB3D_CBLEND, 1 | 38 << 16 | 39 << 24);
    ring_rect(&c, 8, 16, 24, 32, half);
    fence(&c);
    g_assert_cmphex(vram_read(&c, TARGET), ==, 0xffff6600);
    g_assert_cmphex(vram_read(&c, TARGET + (15 * W + 8) * 4), ==, 0xffff6600);
    g_assert_cmphex(vram_read(&c, TARGET + (16 * W + 8) * 4), ==, 0xc2662999);
    g_assert_cmphex(vram_read(&c, TARGET + (31 * W + 23) * 4), ==, 0xc2662999);
    g_assert_cmphex(vram_read(&c, TARGET + (31 * W + 24) * 4), ==, 0xffff6600);

    /* samples that pass are counted, and stored as the first pipe's */
    ring_reg(&c, R_ZB_ZPASS_DATA, 0);
    ring_rect(&c, 0, 0, 10, 5, orange);
    ring_reg(&c, R_SU_REG_DEST, 1);
    ring_reg(&c, R_ZB_ZPASS_ADDR, WRITEBACK + 0x80);
    ring_reg(&c, R_SU_REG_DEST, 2);
    ring_reg(&c, R_ZB_ZPASS_ADDR, WRITEBACK + 0x84);
    fence(&c);
    g_assert_cmpint(qtest_readl(c.qts, WRITEBACK + 0x80), ==, 50);
    g_assert_cmpint(qtest_readl(c.qts, WRITEBACK + 0x84), ==, 0);

    /* a render target in system memory, with bytes swapped */
    ring_reg(&c, R_RB3D_CBLEND, 0);
    ring_reg(&c, R_RB3D_COLOROFFSET0, IB);
    ring_reg(&c, R_RB3D_COLORPITCH0, W | 2 << 19 | CF_ARGB8888 << 21);
    ring_rect(&c, 0, 0, W, H, orange);
    fence(&c);
    g_assert_cmphex(qtest_readl(c.qts, IB + 4), ==, 0x0066ffff);

    /* a texture at the same address is not the copy that is drawn to */
    ring_reg(&c, R_TX_OFFSET_0, IB);
    ring_reg(&c, R_TX_FORMAT0_0, 15 | 15 << 11);
    ring_reg(&c, R_TX_FORMAT1_0, TXF_W8Z8Y8X8);
    ring_reg(&c, R_TX_ENABLE, 1);
    ring_reg(&c, R_US_CONFIG, US_FIRST_NODE_HAS_TEX);
    ring_reg(&c, R_US_TEX_INST_0, 1 << 6 | US_TEX_LD << 15);
    ring_rect(&c, 0, 0, W, H, orange);
    fence(&c);
    card_stop(&c);
}

static void ring_host_data(Card *c, uint32_t datatype, uint32_t width,
                           uint32_t data)
{
    ring(c, 0xc0000000 | 7 << 16 | P3_CNTL_HOSTDATA_BLT << 8);
    ring(c, (GMC(0xcc, SRC_SOURCE_HOST_DATA, 15) & ~0xf01u) | datatype << 8);
    ring(c, pitch_offset(c, TARGET));
    ring(c, 0);
    ring(c, 0);
    ring(c, 0);
    ring(c, 1 << 16 | width);
    ring(c, 1);
    ring(c, data);
}

/*
 * Video memory has one order of bytes, that of the card, and only what comes
 * from outside is swapped. Drivers for a Mac depend on each of these.
 */
static void test_byte_order(void)
{
    static const float white[4] = { 1, 1, 1, 1 };
    Card c;

    card_start(&c, "");
    /* pixels from the CPU: as RBBM_GUICNTL says, for each upload */
    for (int swap = 0; swap <= 2; swap += 2) {
        uint32_t expected = swap ? 0x44332211 : 0x11223344;

        ring_reg(&c, R_RBBM_GUICNTL, swap);
        ring_host_data(&c, 6, 1, 0x11223344);
        fence(&c);
        g_assert_cmphex(rd(&c, R_RBBM_GUICNTL) & 3, ==, swap);
        g_assert_cmphex(vram_read(&c, TARGET), ==, expected);
        ring_host_data(&c, 2, 4, 0x11223344);
        fence(&c);
        g_assert_cmphex(vram_read(&c, TARGET), ==, expected);
    }
    ring_reg(&c, R_RBBM_GUICNTL, 0);

    /* colour buffers: their setting does not count in video memory */
    setup_3d(&c);
    for (int swap = 0; swap <= 2; swap += 2) {
        static const float color[4] = { 1, 0.4, 0, 1 };

        ring_reg(&c, R_RB3D_COLORPITCH0, W | swap << 19 | CF_ARGB8888 << 21);
        ring_rect(&c, 0, 0, W, H, color);
        fence(&c);
        g_assert_cmphex(vram_read(&c, TARGET), ==, 0xffff6600);
    }

    /* pixels of one byte are at their own address */
    ring_reg(&c, R_DP_GUI_MASTER_CNTL, GMC(0, SRC_SOURCE_MEMORY, 13));
    ring_reg(&c, R_DST_PITCH_OFFSET, pitch_offset(&c, TARGET));
    ring_reg(&c, R_DST_Y_X, 0);
    ring_reg(&c, R_DST_HEIGHT_WIDTH, H << 16 | W);
    ring_reg(&c, R_RB3D_COLORPITCH0, W | CF_I8 << 21);
    ring_rect(&c, 1, 0, 2, 1, white);
    fence(&c);
    g_assert_cmphex(vram_read(&c, TARGET), ==, 0x0000ff00);

    /* drivers save the surfaces, and put them back */
    wr(&c, R_SURFACE0_LOWER_BOUND + SURFACE_STRIDE, 0x1000);
    wr(&c, R_SURFACE0_UPPER_BOUND + SURFACE_STRIDE, 0x1fff);
    wr(&c, R_SURFACE0_INFO + SURFACE_STRIDE, 2 << SURF_AP0_SWP_SHIFT);
    g_assert_cmphex(rd(&c, R_SURFACE0_LOWER_BOUND + SURFACE_STRIDE), ==,
                    0x1000);
    g_assert_cmphex(rd(&c, R_SURFACE0_UPPER_BOUND + SURFACE_STRIDE), ==,
                    0x1fff);
    g_assert_cmphex(rd(&c, R_SURFACE0_INFO + SURFACE_STRIDE), ==,
                    2 << SURF_AP0_SWP_SHIFT);
    card_stop(&c);
}

/* The command processor may not wait for the lock of the main loop. */
static void test_dma(void)
{
    static const uint32_t targets[] = {
        0xfffff000,                     /* ROM */
        0xfec00000,                     /* registers of a device */
        0xe0000000,                     /* nothing */
    };
    uint32_t rom;
    Card c;

    card_start(&c, "");
    rom = qtest_readl(c.qts, targets[0]);
    qtest_writel(c.qts, IB, ~rom);
    for (int i = 0; i < ARRAY_SIZE(targets); i++) {
        ring_reg(&c, R_CP_DMA_SRC, IB);
        ring_reg(&c, R_CP_DMA_DST, targets[i]);
        ring_reg(&c, R_CP_DMA_CMD, 4096);
        /* resets take the lock of the card while they hold the other one */
        wr(&c, R_CP_RB_WPTR, c.wptr);
        fence(&c);
    }
    g_assert_cmphex(qtest_readl(c.qts, targets[0]), ==, rom);
    qtest_system_reset(c.qts);
    card_stop(&c);
}

/* A packet that asks for hours of work ends early, and the next one runs. */
static void test_limits(void)
{
    Card c;

    card_start(&c, "");
    ring(&c, 0xc0000000 | 2000 << 16 | P3_CNTL_PAINT_MULTI << 8);
    ring(&c, 6 << 8 | 0x5a << 16);              /* ARGB8888, invert */
    ring(&c, 0xffffffff);
    for (int i = 0; i < 1999; i++) {
        ring(&c, i % 2 ? 0x1fff1fff : 0);
    }
    fence(&c);

    /* a write pointer outside of the ring is nothing to work on */
    wr(&c, R_CP_RB_WPTR, 0x7fffff);
    wr(&c, R_CP_RB_WPTR, c.wptr);
    fence(&c);
    card_stop(&c);
}

static void test_migrate(void)
{
    g_autofree char *file = g_strdup_printf("%s/ati-r300-%d.mig",
                                            g_get_tmp_dir(), getpid());
    g_autofree char *uri = g_strdup_printf("file:%s", file);
    g_autofree char *incoming = g_strdup_printf("-incoming %s", uri);
    static const float white[4] = { 1, 1, 1, 1 };
    Card c;

    card_start(&c, "");
    setup_3d(&c);
    fence(&c);
    qtest_qmp_assert_success(c.qts, "{'execute': 'migrate',"
                             " 'arguments': {'uri': %s}}", uri);
    qtest_qmp_eventwait(c.qts, "STOP");
    for (;;) {
        QDict *r = qtest_qmp(c.qts, "{'execute': 'query-migrate'}");
        QDict *ret = qdict_get_qdict(r, "return");
        bool done = !strcmp(qdict_get_try_str(ret, "status") ?: "", "completed");

        qobject_unref(r);
        if (done) {
            break;
        }
        g_usleep(1000);
    }
    qtest_quit(c.qts);

    /* the state set up before is all there: draw with it */
    c.qts = qtest_initf("-M pc -m 64 -vga none -display none "
                        "-device ati-radeon-9700,vgamem_mb=64,addr=04.0,"
                        "renderer=software %s", incoming);
    qtest_qmp_eventwait(c.qts, "RESUME");
    c.bus->qts = c.qts;
    ring_rect(&c, 0, 0, W, H, white);
    fence(&c);
    g_assert_cmphex(vram_read(&c, TARGET), ==, 0xffffffff);
    card_stop(&c);
    unlink(file);
}

/* ---- garbage ---- */

/*
 * Random but well-formed packets: registers that matter with values that are
 * often plausible, draws, blits, and then nonsense. The card has to survive,
 * and to answer afterwards.
 */
static void test_random(void)
{
    static const uint16_t ranges[][2] = {
        { 0x1404, 0x1600 }, { 0x1640, 0x16f4 }, { 0x1d98, 0x1dac },
        { 0x2080, 0x20f0 }, { 0x2140, 0x22dc }, { 0x4000, 0x4030 },
        { 0x4100, 0x4104 }, { 0x4200, 0x42c8 }, { 0x4300, 0x4370 },
        { 0x43a4, 0x43e8 }, { 0x4400, 0x45fc }, { 0x4600, 0x4bd8 },
        { 0x4c00, 0x4dfc }, { 0x4e00, 0x4e90 }, { 0x4f00, 0x4f5c },
    };
    static const uint8_t ops[] = {
        P3_3D_LOAD_VBPNTR, P3_3D_CLEAR_ZMASK, P3_INDX_BUFFER,
        P3_3D_DRAW_VBUF_2, P3_3D_DRAW_IMMD_2, P3_3D_DRAW_INDX_2,
        P3_3D_CLEAR_CMASK, P3_CNTL_PAINT, P3_CNTL_BITBLT,
        P3_CNTL_HOSTDATA_BLT, P3_CNTL_PAINT_MULTI, P3_CNTL_BITBLT_MULTI,
        P3_BITBLT_RECT,
    };
    unsigned rounds = g_test_slow() ? 400 : 20;
    Card c;

    card_start(&c, "");
    for (unsigned i = 0; i < rounds; i++) {
        setup_3d(&c);
        for (int k = 0; k < 40; k++) {
            uint32_t r = g_test_rand_int(), v = g_test_rand_int();
            unsigned n;

            switch (r % 8) {
            case 0 ... 5:
                n = (r >> 4) % ARRAY_SIZE(ranges);
                n = ranges[n][0] + (r >> 8) % (ranges[n][1] - ranges[n][0] + 4);
                if (v % 4 == 0) {
                    v = 1u << (v >> 8) % 32;
                } else if (v % 4 == 1) {
                    v = c.vram + (v >> 4) % (65 * MiB);
                }
                /* small pictures, or this takes forever */
                if ((n & ~3u) != R_SC_SCISSORS_BR && (n & ~3u) != R_DST_WIDTH &&
                    (n & ~3u) != R_DST_HEIGHT_WIDTH &&
                    (n & ~3u) != R_DST_WIDTH_HEIGHT &&
                    (n & ~3u) != R_DST_WIDTH_X) {
                    ring_reg(&c, n & ~3u, v);
                }
                break;
            default:
                n = 1 + (r >> 8) % 24;
                ring(&c, 0xc0000000 | (n - 1) << 16 |
                         ops[(r >> 16) % ARRAY_SIZE(ops)] << 8);
                for (unsigned j = 0; j < n; j++) {
                    uint32_t d = g_test_rand_int();

                    ring(&c, j ? d & 0x003f007f : (d & 0x3fffff) | 6 << 16);
                }
                break;
            }
        }
        fence(&c);
        if (i % 16 == 0) {
            /* and dwords without any meaning, in an indirect buffer */
            for (int k = 0; k < 256; k++) {
                qtest_writel(c.qts, IB + k * 4, g_test_rand_int());
            }
            ring(&c, 1 << 16 | R_CP_IB_BASE / 4);
            ring(&c, IB);
            ring(&c, 256);
            wr(&c, R_CP_RB_WPTR, c.wptr);
            wait_idle(&c);
            /* that may have hit any register: start over */
            card_stop(&c);
            card_start(&c, "");
        }
    }
    card_stop(&c);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("ati-r300/registers", test_registers);
    qtest_add_func("ati-r300/apertures", test_apertures);
    qtest_add_func("ati-r300/ring", test_ring);
    qtest_add_func("ati-r300/2d", test_2d);
    qtest_add_func("ati-r300/3d", test_3d);
    qtest_add_func("ati-r300/byte-order", test_byte_order);
    qtest_add_func("ati-r300/dma", test_dma);
    qtest_add_func("ati-r300/limits", test_limits);
    qtest_add_func("ati-r300/migrate", test_migrate);
    qtest_add_func("ati-r300/random", test_random);
    return g_test_run();
}
