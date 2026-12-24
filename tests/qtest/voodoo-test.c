/*
 * QTest testcase for the 3dfx Voodoo Graphics and Voodoo2
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/units.h"
#include "libqtest.h"
#include "libqos/pci-pc.h"
#include "hw/pci/pci_ids.h"
#include "hw/pci/pci_regs.h"

#define REG_STATUS          0x000
#define REG_VERTEX_AX       0x008
#define REG_START_R         0x020
#define REG_DRDX            0x040
#define REG_TRIANGLE_CMD    0x080
#define REG_COLOR_PATH      0x104
#define REG_FOG_MODE        0x108
#define REG_ALPHA_MODE      0x10c
#define REG_FBZ_MODE        0x110
#define REG_LFB_MODE        0x114
#define REG_CLIP_X          0x118
#define REG_CLIP_Y          0x11c
#define REG_NOP             0x120
#define REG_FASTFILL        0x124
#define REG_SWAP            0x128
#define REG_ZA_COLOR        0x130
#define REG_CHROMA_KEY      0x134
#define REG_COLOR0          0x144
#define REG_COLOR1          0x148
#define REG_ZFUNC_FAIL      0x154
#define REG_PIXELS_OUT      0x15c
#define REG_CMDFIFO_BASE    0x1e0
#define REG_FOG_COLOR       0x12c
#define REG_FOG_TABLE       0x160
#define REG_CMDFIFO_BUMP    0x1e4
#define REG_CMDFIFO_RDPTR   0x1e8
#define REG_CMDFIFO_AMIN    0x1ec
#define REG_CMDFIFO_AMAX    0x1f0
#define REG_CMDFIFO_DEPTH   0x1f4
#define REG_CMDFIFO_HOLES   0x1f8
#define REG_INIT4           0x200
#define REG_BACK_PORCH      0x208
#define REG_DIMENSIONS      0x20c
#define REG_INIT0           0x210
#define REG_INIT1           0x214
#define REG_INIT2           0x218
#define REG_INIT3           0x21c
#define REG_HSYNC           0x220
#define REG_VSYNC           0x224
#define REG_CLUT_DATA       0x228
#define REG_DAC_DATA        0x22c
#define REG_INIT5           0x244
#define REG_INIT6           0x248
#define REG_INIT7           0x24c
#define REG_BLT_DST_BASE    0x2c4
#define REG_BLT_STRIDES     0x2c8
#define REG_BLT_DST_XY      0x2e4
#define REG_BLT_SIZE        0x2e8
#define REG_BLT_ROP         0x2ec
#define REG_BLT_COLOR       0x2f0
#define REG_BLT_COMMAND     0x2f8
#define REG_TEXTURE_MODE    0x300
#define REG_TLOD            0x304
#define REG_TEX_BASE        0x30c
#define REG_NCC_TABLE       0x324

#define CMDFIFO             0x200000
#define LFB                 0x400000
#define TEXTURE             0x800000

#define STATUS_BUSY         BIT(9)

#define FBZ_CLIP            BIT(0)
#define FBZ_CHROMA          BIT(1)
#define FBZ_WBUFFER         BIT(3)
#define FBZ_DEPTH_TEST      BIT(4)
#define FBZ_DEPTH_LESS      (1 << 5)
#define FBZ_RGB_WRITE       BIT(9)
#define FBZ_AUX_WRITE       BIT(10)
#define FBZ_Y_ORIGIN        BIT(17)

/* Color path: pass color1, the iterated color or the texture */
#define CP_COLOR1           (2 | 2 << 2)
#define CP_ITERATED         0
#define CP_TEXTURE          (1 | 1 << 2 | BIT(27))

/* Texture combine: the texel of this TMU */
#define TC_LOCAL            (BIT(12) | BIT(18) | BIT(21) | BIT(27))

/* 640x480: 10 tiles of 64 pixels, buffers of 150 pages */
#define PAGES               150

typedef struct Voodoo {
    QTestState *qts;
    QPCIBus *bus;
    QPCIDevice *dev;
    QPCIBar bar;
    bool v2;
} Voodoo;

static void reg_write(Voodoo *v, uint32_t reg, uint32_t val)
{
    qpci_io_writel(v->dev, v->bar, reg, val);
}

static uint32_t reg_read(Voodoo *v, uint32_t reg)
{
    return qpci_io_readl(v->dev, v->bar, reg);
}

static uint16_t pixel(Voodoo *v, int x, int y)
{
    return qpci_io_readw(v->dev, v->bar, LFB + y * 2048 + x * 2);
}

static void wait_idle(Voodoo *v)
{
    int i;

    for (i = 0; reg_read(v, REG_STATUS) & STATUS_BUSY; i++) {
        g_assert_cmpint(i, <, 20000);
        g_usleep(100);
    }
}

static void voodoo_start(Voodoo *v, const char *type, const char *opts)
{
    v->v2 = g_str_equal(type, "voodoo2");
    v->qts = qtest_initf("-M pc -nodefaults -vga std -device %s,addr=5%s",
                         type, opts);
    v->bus = qpci_new_pc(v->qts, NULL);
    v->dev = qpci_device_find(v->bus, QPCI_DEVFN(5, 0));
    g_assert_nonnull(v->dev);
    qpci_device_enable(v->dev);
    v->bar = qpci_iomap(v->dev, 0, NULL);
}

static void voodoo_stop(Voodoo *v)
{
    g_free(v->dev);
    qpci_free_pc(v->bus);
    qtest_quit(v->qts);
}

/* 640x480, two color buffers and a depth buffer; draw to the front buffer */
static void voodoo_mode(Voodoo *v)
{
    qpci_config_writel(v->dev, 0x40, 1);
    reg_write(v, REG_INIT0, 1);
    reg_write(v, REG_INIT1, 10 << 4 | 2 << 20 | BIT(3));
    reg_write(v, REG_INIT2, PAGES << 11 | BIT(22));
    reg_write(v, REG_INIT3, 479 << 22);
    reg_write(v, REG_HSYNC, 704 << 16 | 96);
    reg_write(v, REG_VSYNC, 523 << 16 | 2);
    reg_write(v, REG_BACK_PORCH, 25 << 16 | 38);
    reg_write(v, REG_DIMENSIONS, 480 << 16 | 639);
    qpci_config_writel(v->dev, 0x40, 2);

    reg_write(v, REG_LFB_MODE, 0);
    reg_write(v, REG_CLIP_X, 640);
    reg_write(v, REG_CLIP_Y, 480);
    reg_write(v, REG_FBZ_MODE, FBZ_RGB_WRITE | FBZ_AUX_WRITE | FBZ_CLIP);
    reg_write(v, REG_ZA_COLOR, 0xffff);
    reg_write(v, REG_COLOR1, 0);
    reg_write(v, REG_FASTFILL, 0);
    reg_write(v, REG_FBZ_MODE, FBZ_RGB_WRITE | FBZ_CLIP);
}

static void triangle(Voodoo *v, int ax, int ay, int bx, int by, int cx, int cy)
{
    int c[] = { ax, ay, bx, by, cx, cy };
    int i;

    for (i = 0; i < 6; i++) {
        reg_write(v, REG_VERTEX_AX + i * 4, (c[i] * 16) & 0xffff);
    }
    reg_write(v, REG_TRIANGLE_CMD, 0);
}

static void flat_triangle(Voodoo *v, uint32_t color, int x, int y, int size)
{
    reg_write(v, REG_COLOR_PATH, CP_COLOR1);
    reg_write(v, REG_COLOR1, color);
    triangle(v, x, y, x + size, y, x, y + size);
}

static void test_identify(gconstpointer data)
{
    Voodoo v;
    int i;
    static const uint8_t pll[] = { 0x1, 0x55, 0x7, 0x71, 0xb, 0x79 };

    voodoo_start(&v, data, "");
    g_assert_cmphex(qpci_config_readw(v.dev, PCI_VENDOR_ID), ==,
                    PCI_VENDOR_ID_3DFX);
    g_assert_cmphex(qpci_config_readw(v.dev, PCI_DEVICE_ID), ==,
                    v.v2 ? PCI_DEVICE_ID_3DFX_VOODOO2 :
                           PCI_DEVICE_ID_3DFX_VOODOO);
    g_assert_cmpint(reg_read(&v, REG_STATUS) & STATUS_BUSY, ==, 0);
    g_assert_cmphex(reg_read(&v, REG_STATUS) & 0x3f, ==, 0x3f);

    /* The init registers are write protected */
    reg_write(&v, REG_INIT4, 0x12345678);
    g_assert_cmphex(reg_read(&v, REG_INIT4), ==, 1);

    /* Drivers find out about the clock generator like this */
    qpci_config_writel(v.dev, 0x40, 5);
    for (i = 0; i < sizeof(pll); i += 2) {
        reg_write(&v, REG_DAC_DATA, 7 << 8 | pll[i]);
        reg_write(&v, REG_DAC_DATA, 5 << 8 | BIT(11));
        g_assert_cmphex(reg_read(&v, REG_INIT2) & 0xff, ==, pll[i + 1]);
    }
    voodoo_stop(&v);
}

static void test_lfb(gconstpointer data)
{
    Voodoo v;

    voodoo_start(&v, data, "");
    voodoo_mode(&v);

    /* 16 bit writes in both halves, two pixels in one word */
    qpci_io_writew(v.dev, v.bar, LFB + 7 * 2048 + 10, 0x1234);
    qpci_io_writew(v.dev, v.bar, LFB + 7 * 2048 + 12, 0x5678);
    qpci_io_writel(v.dev, v.bar, LFB + 7 * 2048 + 16, 0xabcdef01);
    g_assert_cmphex(pixel(&v, 5, 7), ==, 0x1234);
    g_assert_cmphex(pixel(&v, 6, 7), ==, 0x5678);
    g_assert_cmphex(pixel(&v, 7, 7), ==, 0);
    g_assert_cmphex(pixel(&v, 8, 7), ==, 0xef01);
    g_assert_cmphex(pixel(&v, 9, 7), ==, 0xabcd);

    /* 8888, and with the components in the order BGRA */
    reg_write(&v, REG_LFB_MODE, 5);
    qpci_io_writel(v.dev, v.bar, LFB + 8 * 4096 + 4 * 4, 0xfff80408);
    reg_write(&v, REG_LFB_MODE, 5 | 3 << 9);
    qpci_io_writel(v.dev, v.bar, LFB + 8 * 4096 + 5 * 4, 0x0804f8ff);
    reg_write(&v, REG_LFB_MODE, 0);
    g_assert_cmphex(pixel(&v, 4, 8), ==, 0xf821);
    g_assert_cmphex(pixel(&v, 5, 8), ==, 0xf821);

    /* Lines from the bottom */
    reg_write(&v, REG_LFB_MODE, BIT(13));
    qpci_io_writew(v.dev, v.bar, LFB, 0x4321);
    g_assert_cmphex(pixel(&v, 0, 0), ==, 0x4321);
    reg_write(&v, REG_LFB_MODE, 0);
    g_assert_cmphex(pixel(&v, 0, 479), ==, 0x4321);
    voodoo_stop(&v);
}

static void test_triangle(gconstpointer data)
{
    Voodoo v;
    int x, y, count = 0;

    voodoo_start(&v, data, "");
    voodoo_mode(&v);
    reg_write(&v, REG_NOP, 1);
    flat_triangle(&v, 0xff0000, 100, 50, 16);
    for (y = 48; y < 70; y++) {
        for (x = 98; x < 120; x++) {
            /* The center of the pixel is inside, the right edge is not */
            bool in = x >= 100 && y >= 50 && (x - 100) + (y - 50) < 15;

            g_assert_cmphex(pixel(&v, x, y), ==, in ? 0xf800 : 0);
            count += in;
        }
    }
    g_assert_cmpint(reg_read(&v, REG_PIXELS_OUT), ==, count);

    /* Two triangles that share an edge draw each pixel once */
    reg_write(&v, REG_NOP, 1);
    reg_write(&v, REG_COLOR1, 0x00ff00);
    triangle(&v, 200, 100, 233, 107, 211, 139);
    triangle(&v, 233, 107, 211, 139, 247, 151);
    x = reg_read(&v, REG_PIXELS_OUT);
    count = 0;
    for (y = 100; y < 152; y++) {
        for (x = 200; x < 248; x++) {
            count += pixel(&v, x, y) == 0x07e0;
        }
    }
    g_assert_cmpint(reg_read(&v, REG_PIXELS_OUT), ==, count);

    /* Iterated color: red goes from 0 to 240 in steps of 16 */
    reg_write(&v, REG_COLOR_PATH, CP_ITERATED | BIT(28));
    for (x = 0; x < 16; x++) {
        reg_write(&v, x < 8 ? REG_START_R + x * 4 : REG_DRDX + x * 4, 0);
    }
    for (x = 0; x < 16; x++) {
        reg_write(&v, REG_DRDX + x * 4, 0);
    }
    reg_write(&v, REG_DRDX, 16 << 12);
    triangle(&v, 300, 200, 332, 200, 300, 232);
    for (x = 0; x < 16; x++) {
        g_assert_cmphex(pixel(&v, 300 + x, 200), ==, (x * 16 >> 3) << 11);
    }
    /* This value would be 256: it must not wrap */
    g_assert_cmphex(pixel(&v, 320, 200), ==, 0xf800);
    voodoo_stop(&v);
}

static void test_clip(gconstpointer data)
{
    Voodoo v;

    voodoo_start(&v, data, "");
    voodoo_mode(&v);
    reg_write(&v, REG_CLIP_X, 10 << 16 | 20);
    reg_write(&v, REG_CLIP_Y, 30 << 16 | 40);
    flat_triangle(&v, 0xffffff, 0, 0, 200);
    g_assert_cmphex(pixel(&v, 9, 30), ==, 0);
    g_assert_cmphex(pixel(&v, 10, 29), ==, 0);
    g_assert_cmphex(pixel(&v, 10, 30), ==, 0xffff);
    g_assert_cmphex(pixel(&v, 19, 39), ==, 0xffff);
    g_assert_cmphex(pixel(&v, 20, 39), ==, 0);
    g_assert_cmphex(pixel(&v, 19, 40), ==, 0);

    /* With the origin at the bottom, the window is flipped as well */
    reg_write(&v, REG_FBZ_MODE, FBZ_RGB_WRITE | FBZ_CLIP | FBZ_Y_ORIGIN);
    flat_triangle(&v, 0x0000ff, 0, 0, 200);
    g_assert_cmphex(pixel(&v, 10, 479 - 29), ==, 0);
    g_assert_cmphex(pixel(&v, 10, 479 - 30), ==, 0x001f);
    g_assert_cmphex(pixel(&v, 10, 479 - 39), ==, 0x001f);
    g_assert_cmphex(pixel(&v, 10, 479 - 40), ==, 0);
    reg_write(&v, REG_COLOR1, 0x00ff00);
    reg_write(&v, REG_FASTFILL, 0);
    g_assert_cmphex(pixel(&v, 10, 479 - 29), ==, 0);
    g_assert_cmphex(pixel(&v, 10, 479 - 30), ==, 0x07e0);
    g_assert_cmphex(pixel(&v, 10, 479 - 39), ==, 0x07e0);
    g_assert_cmphex(pixel(&v, 10, 479 - 40), ==, 0);
    voodoo_stop(&v);
}

static void test_depth(gconstpointer data)
{
    Voodoo v;

    voodoo_start(&v, data, "");
    voodoo_mode(&v);
    reg_write(&v, REG_NOP, 1);
    reg_write(&v, REG_FBZ_MODE, FBZ_RGB_WRITE | FBZ_AUX_WRITE | FBZ_CLIP |
                                FBZ_DEPTH_TEST | FBZ_DEPTH_LESS);
    reg_write(&v, REG_START_R + 12, 0x1000 << 12);
    flat_triangle(&v, 0xff0000, 0, 0, 32);
    g_assert_cmphex(pixel(&v, 3, 3), ==, 0xf800);

    /* Farther away: hidden; nearer: visible */
    reg_write(&v, REG_START_R + 12, 0x2000 << 12);
    flat_triangle(&v, 0x00ff00, 0, 0, 32);
    g_assert_cmphex(pixel(&v, 3, 3), ==, 0xf800);
    g_assert_cmpint(reg_read(&v, REG_ZFUNC_FAIL), >, 0);
    reg_write(&v, REG_START_R + 12, 0x0800 << 12);
    flat_triangle(&v, 0x0000ff, 0, 0, 32);
    g_assert_cmphex(pixel(&v, 3, 3), ==, 0x001f);

    /* Read the depth buffer */
    reg_write(&v, REG_LFB_MODE, 2 << 6);
    g_assert_cmphex(pixel(&v, 3, 3), ==, 0x0800);
    g_assert_cmphex(pixel(&v, 40, 3), ==, 0xffff);
    voodoo_stop(&v);
}

static void test_wbuffer(gconstpointer data)
{
    static const struct {
        uint32_t w;             /* 2.30 */
        uint16_t depth;
    } values[] = {
        { 1u << 30, 0x0000 }, { 1u << 29, 0x1000 }, { 3u << 28, 0x0800 },
        { 1u << 16, 0xe000 }, { 0x4000, 0xffff }, { 0, 0xffff },
    };
    Voodoo v;
    int i;

    voodoo_start(&v, data, "");
    voodoo_mode(&v);
    /* The last entry of the fog table is all fog */
    for (i = 0; i < 32; i++) {
        reg_write(&v, REG_FOG_TABLE + i * 4, i == 31 ? 0xff000000 : 0);
    }
    reg_write(&v, REG_FOG_COLOR, 0x00ff00);
    reg_write(&v, REG_FOG_MODE, 1);
    reg_write(&v, REG_FBZ_MODE, FBZ_RGB_WRITE | FBZ_AUX_WRITE | FBZ_CLIP |
                                FBZ_WBUFFER);
    reg_write(&v, REG_LFB_MODE, 2 << 6);
    for (i = 0; i < ARRAY_SIZE(values); i++) {
        reg_write(&v, REG_START_R + 28, values[i].w);
        flat_triangle(&v, 0xff0000, i * 40, 0, 32);
        g_assert_cmphex(pixel(&v, i * 40, 0), ==, values[i].depth);
    }
    reg_write(&v, REG_LFB_MODE, 0);
    g_assert_cmphex(pixel(&v, 0, 0), ==, 0xf800);
    g_assert_cmphex(pixel(&v, 160, 0), ==, 0x07e0);
    g_assert_cmphex(pixel(&v, 200, 0), ==, 0x07e0);
    voodoo_stop(&v);
}

static void test_blend(gconstpointer data)
{
    Voodoo v;

    voodoo_start(&v, data, "");
    voodoo_mode(&v);
    flat_triangle(&v, 0x0000f8, 0, 0, 32);

    /* Source and destination both with factor one */
    reg_write(&v, REG_ALPHA_MODE, BIT(4) | 4 << 8 | 4 << 12);
    flat_triangle(&v, 0xf80000, 0, 0, 32);
    g_assert_cmphex(pixel(&v, 3, 3), ==, 0xf81f);

    /* Alpha test: equal to the reference value */
    reg_write(&v, REG_ALPHA_MODE, BIT(0) | 2 << 1 | 0x40 << 24);
    flat_triangle(&v, 0x41ffffff, 0, 0, 32);
    g_assert_cmphex(pixel(&v, 3, 3), ==, 0xf81f);
    flat_triangle(&v, 0x40ffffff, 0, 0, 32);
    g_assert_cmphex(pixel(&v, 3, 3), ==, 0xffff);

    /* Chroma key */
    reg_write(&v, REG_ALPHA_MODE, 0);
    reg_write(&v, REG_CHROMA_KEY, 0x00ff00);
    reg_write(&v, REG_FBZ_MODE, FBZ_RGB_WRITE | FBZ_CLIP | FBZ_CHROMA);
    flat_triangle(&v, 0x00ff00, 0, 0, 32);
    g_assert_cmphex(pixel(&v, 3, 3), ==, 0xffff);
    flat_triangle(&v, 0x00fe00, 0, 0, 32);
    g_assert_cmphex(pixel(&v, 3, 3), ==, 0x07e0);
    voodoo_stop(&v);
}

/* One texel per pixel */
static void texture_setup(Voodoo *v, uint32_t format)
{
    int i;

    for (i = 0; i < 8; i++) {
        reg_write(v, REG_START_R + i * 4, 0);
        reg_write(v, REG_DRDX + i * 4, 0);
        reg_write(v, REG_DRDX + 0x20 + i * 4, 0);
    }
    reg_write(v, REG_DRDX + 0x14, 1 << 18);             /* dSdX */
    reg_write(v, REG_DRDX + 0x20 + 0x18, 1 << 18);      /* dTdY */
    reg_write(v, REG_TEXTURE_MODE, format << 8 | TC_LOCAL);
    reg_write(v, REG_TLOD, 0);
    reg_write(v, REG_TEX_BASE, 0);
}

static void test_texture(gconstpointer data)
{
    Voodoo v;
    int x, y, i;

    voodoo_start(&v, data, "");
    voodoo_mode(&v);

    /* 565: each texel has its coordinates in it */
    texture_setup(&v, 10);
    for (y = 0; y < 16; y++) {
        for (x = 0; x < 16; x += 2) {
            uint32_t t = y << 5 | x;

            qpci_io_writel(v.dev, v.bar, TEXTURE | y << 9 | x << 1,
                           t | (t + 1) << 16);
        }
    }
    reg_write(&v, REG_COLOR_PATH, CP_TEXTURE);
    triangle(&v, 0, 0, 32, 0, 0, 32);
    for (y = 0; y < 16; y++) {
        for (x = 0; x < 16; x++) {
            if (x + y < 31) {
                g_assert_cmphex(pixel(&v, x, y), ==, y << 5 | x);
            }
        }
    }

    /* 8 bit with a palette */
    texture_setup(&v, 5);
    for (i = 0; i < 16; i++) {
        reg_write(&v, REG_NCC_TABLE + 16 + (i & 1) * 4,
                  BIT(31) | (i >> 1) << 24 | (i * 16) << 16 | (i * 8));
    }
    for (x = 0; x < 16; x += 4) {
        qpci_io_writel(v.dev, v.bar, TEXTURE | x << 1,
                       (0x03020100 + x * 0x01010101));
    }
    triangle(&v, 64, 64, 96, 64, 64, 96);
    for (x = 0; x < 16; x++) {
        g_assert_cmphex(pixel(&v, 64 + x, 64), ==,
                        (x * 16 >> 3) << 11 | x * 8 >> 3);
    }

    /*
     * A level of 2x2 texels: a word for each line, of which only the lower
     * half exists.  S and T are in units of level 0, so 128 texels per pixel.
     */
    reg_write(&v, REG_DRDX + 0x14, 1 << 25);
    reg_write(&v, REG_DRDX + 0x20 + 0x18, 1 << 25);
    reg_write(&v, REG_TLOD, 7 << 2 | 7 << 8);
    qpci_io_writel(v.dev, v.bar, TEXTURE | 7 << 17, 0xffff0201);
    qpci_io_writel(v.dev, v.bar, TEXTURE | 7 << 17 | 1 << 9, 0xffff0403);
    triangle(&v, 200, 64, 208, 64, 200, 72);
    for (i = 0; i < 4; i++) {
        x = (i & 1) + 1 + (i >> 1) * 2;
        g_assert_cmphex(pixel(&v, 200 + (i & 1), 64 + (i >> 1)), ==,
                        (x * 16 >> 3) << 11 | x * 8 >> 3);
    }
    reg_write(&v, REG_DRDX + 0x14, 1 << 18);

    /* This TMU passes on what is upstream, 0, and adds its alpha */
    texture_setup(&v, 11);
    qpci_io_writel(v.dev, v.bar, TEXTURE, 0x00008000);
    reg_write(&v, REG_TEXTURE_MODE, 11 << 8 | BIT(19));
    triangle(&v, 300, 64, 304, 64, 300, 68);
    g_assert_cmphex(pixel(&v, 300, 64), ==, 0xffff);
    g_assert_cmphex(pixel(&v, 301, 64), ==, 0);
    voodoo_stop(&v);
}

static void test_swap(gconstpointer data)
{
    Voodoo v;
    uint32_t status;

    voodoo_start(&v, data, "");
    voodoo_mode(&v);
    /* Draw to the back buffer */
    reg_write(&v, REG_FBZ_MODE, FBZ_RGB_WRITE | FBZ_CLIP | 1 << 14);
    flat_triangle(&v, 0xffffff, 0, 0, 32);
    g_assert_cmphex(pixel(&v, 3, 3), ==, 0);

    /* Not synchronized to the vertical retrace */
    reg_write(&v, REG_SWAP, 0);
    g_assert_cmphex(pixel(&v, 3, 3), ==, 0xffff);
    g_assert_cmpint(extract32(reg_read(&v, REG_STATUS), 10, 2), ==, 1);

    /* Synchronized: it has to wait until the clock advances */
    reg_write(&v, REG_SWAP, 1);
    status = reg_read(&v, REG_STATUS);
    g_assert_cmphex(status & STATUS_BUSY, ==, STATUS_BUSY);
    g_assert_cmpint(extract32(status, 28, 3), ==, 1);
    g_usleep(1000);
    g_assert_cmphex(reg_read(&v, REG_STATUS) & STATUS_BUSY, ==, STATUS_BUSY);
    qtest_clock_step(v.qts, 20000000);
    wait_idle(&v);
    status = reg_read(&v, REG_STATUS);
    g_assert_cmpint(extract32(status, 28, 3), ==, 0);
    g_assert_cmpint(extract32(status, 10, 2), ==, 0);

    g_assert_cmphex(pixel(&v, 3, 3), ==, 0);
    voodoo_stop(&v);
}

static uint32_t screen_pixel(const uint8_t *ppm, int x, int y)
{
    const uint8_t *p = ppm + strlen("P6\n640 480\n255\n") + (y * 640 + x) * 3;

    return p[0] << 16 | p[1] << 8 | p[2];
}

/* The picture on the monitor, which is that of the VGA card or our own */
static void test_display(gconstpointer data)
{
    g_autofree char *dir = g_dir_make_tmp("voodoo-test-XXXXXX", NULL);
    g_autofree char *file = g_build_filename(dir, "screen.ppm", NULL);
    g_autofree char *ppm = NULL;
    gsize size;
    Voodoo v;
    int i;

    voodoo_start(&v, data, "");
    voodoo_mode(&v);
    /* A dark ramp, to tell it from the default one.  0 means 256 at the end. */
    for (i = 0; i <= 32; i++) {
        reg_write(&v, REG_CLUT_DATA, i << 24 | (i * i / 4 & 0xff) * 0x010101);
    }
    flat_triangle(&v, 0xffffff, 0, 0, 32);
    flat_triangle(&v, 0x840000, 100, 0, 32);
    wait_idle(&v);

    qtest_qmp_assert_success(v.qts, "{ 'execute': 'screendump', "
                             "'arguments': { 'filename': %s } }", file);
    g_assert_true(g_file_get_contents(file, &ppm, &size, NULL));
    g_assert_cmpint(size, ==, strlen("P6\n640 480\n255\n") + 640 * 480 * 3);
    g_assert_true(g_str_has_prefix(ppm, "P6\n640 480\n255\n"));
    /* 255 is 7/8 of the way from entry 31 (240) to entry 32 (256) */
    g_assert_cmphex(screen_pixel((uint8_t *)ppm, 3, 3), ==, 0xfefefe);
    /* 0x84 is half way from entry 16 (64) to entry 17 (72) */
    g_assert_cmphex(screen_pixel((uint8_t *)ppm, 103, 3), ==, 0x440000);
    g_assert_cmphex(screen_pixel((uint8_t *)ppm, 50, 3), ==, 0);
    g_clear_pointer(&ppm, g_free);

    /* Back to the VGA card */
    qpci_config_writel(v.dev, 0x40, 1);
    reg_write(&v, REG_INIT0, 0);
    qtest_qmp_assert_success(v.qts, "{ 'execute': 'screendump', "
                             "'arguments': { 'filename': %s } }", file);
    g_assert_true(g_file_get_contents(file, &ppm, &size, NULL));
    if (g_str_has_prefix(ppm, "P6\n640 480\n255\n")) {
        g_assert_cmphex(screen_pixel((uint8_t *)ppm, 103, 3), !=, 0x440000);
    }
    unlink(file);
    rmdir(dir);
    voodoo_stop(&v);
}

static void cmdfifo_setup(Voodoo *v)
{
    qpci_config_writel(v->dev, 0x40, 1);
    /* Four pages behind the three buffers */
    reg_write(v, REG_CMDFIFO_BASE, (3 * PAGES + 3) << 16 | 3 * PAGES);
    reg_write(v, REG_CMDFIFO_RDPTR, 3 * PAGES * 4096);
    reg_write(v, REG_CMDFIFO_AMIN, 3 * PAGES * 4096 - 4);
    reg_write(v, REG_CMDFIFO_AMAX, 3 * PAGES * 4096 - 4);
    reg_write(v, REG_CMDFIFO_DEPTH, 0);
    reg_write(v, REG_CMDFIFO_HOLES, 0);
    reg_write(v, REG_INIT7, BIT(8));
    qpci_config_writel(v->dev, 0x40, 2);
}

static uint32_t float_bits(float f)
{
    union { float f; uint32_t i; } u = { .f = f };

    return u.i;
}

static void test_cmdfifo(void)
{
    Voodoo v;
    uint32_t cmds[] = {
        /* Two registers in a row: color path and (skipping one) fbzMode */
        4 | (REG_COLOR_PATH / 4) << 3 | BIT(15) | BIT(18),
        CP_ITERATED, FBZ_RGB_WRITE | FBZ_CLIP,
        /* A strip of 4 vertices with packed colors: a square */
        3 | 1 << 3 | 4 << 6 | BIT(10) | BIT(28),
        float_bits(10), float_bits(10), 0x00ff00,
        float_bits(20), float_bits(10), 0x00ff00,
        float_bits(10), float_bits(20), 0x00ff00,
        float_bits(20), float_bits(20), 0x00ff00,
    };
    uint32_t jump = 3 << 3 | 3 * PAGES * 1024 << 6;
    int i;

    voodoo_start(&v, "voodoo2", "");
    voodoo_mode(&v);
    wait_idle(&v);
    cmdfifo_setup(&v);
    for (i = 0; i < ARRAY_SIZE(cmds); i++) {
        /* Out of order: this leaves holes that are filled later */
        qpci_io_writel(v.dev, v.bar, CMDFIFO + (i ^ 1) * 4, cmds[i ^ 1]);
    }
    wait_idle(&v);
    g_assert_cmpint(reg_read(&v, REG_CMDFIFO_DEPTH), ==, 0);
    g_assert_cmphex(reg_read(&v, REG_CMDFIFO_RDPTR), ==,
                    3 * PAGES * 4096 + sizeof(cmds));
    g_assert_cmphex(pixel(&v, 9, 10), ==, 0);
    g_assert_cmphex(pixel(&v, 10, 10), ==, 0x07e0);
    g_assert_cmphex(pixel(&v, 19, 19), ==, 0x07e0);
    g_assert_cmphex(pixel(&v, 20, 19), ==, 0);

    /* Back to the start, where the commands are still in memory */
    qpci_io_writel(v.dev, v.bar, CMDFIFO + i * 4, jump);
    wait_idle(&v);
    g_assert_cmphex(reg_read(&v, REG_CMDFIFO_RDPTR), ==, 3 * PAGES * 4096);

    /* A jump to itself ends when the depth says so */
    qpci_io_writel(v.dev, v.bar, CMDFIFO, jump);
    qpci_config_writel(v.dev, 0x40, 1);
    reg_write(&v, REG_CMDFIFO_DEPTH, 0xffff);
    qpci_io_writel(v.dev, v.bar, CMDFIFO + 4, jump);
    wait_idle(&v);

    /* Without counting of holes, the CPU has to tell what it wrote */
    reg_write(&v, REG_INIT7, 0);
    reg_write(&v, REG_COLOR0, 0);
    wait_idle(&v);
    cmdfifo_setup(&v);
    qpci_config_writel(v.dev, 0x40, 1);
    reg_write(&v, REG_INIT7, BIT(8) | BIT(10));
    qpci_io_writel(v.dev, v.bar, CMDFIFO, 1 | (REG_COLOR0 / 4) << 3 | 1 << 16);
    qpci_io_writel(v.dev, v.bar, CMDFIFO + 4, 0x12345678);
    g_assert_cmphex(reg_read(&v, REG_COLOR0), ==, 0);
    reg_write(&v, REG_CMDFIFO_BUMP, 2);
    g_assert_cmphex(reg_read(&v, REG_COLOR0), ==, 0x12345678);
    voodoo_stop(&v);
}

static void test_blit(void)
{
    Voodoo v;

    voodoo_start(&v, "voodoo2", "");
    voodoo_mode(&v);
    reg_write(&v, REG_BLT_DST_BASE, 0);
    reg_write(&v, REG_BLT_STRIDES, 1280 << 16 | 1280);
    reg_write(&v, REG_BLT_ROP, 0xcccc);
    reg_write(&v, REG_BLT_COLOR, 0x1234);
    reg_write(&v, REG_BLT_DST_XY, 20 << 16 | 10);
    reg_write(&v, REG_BLT_SIZE, 7 << 16 | 15);
    reg_write(&v, REG_BLT_COMMAND, BIT(31) | 2 | 2 << 3);
    g_assert_cmphex(pixel(&v, 9, 20), ==, 0);
    g_assert_cmphex(pixel(&v, 10, 20), ==, 0x1234);
    g_assert_cmphex(pixel(&v, 25, 27), ==, 0x1234);
    g_assert_cmphex(pixel(&v, 26, 27), ==, 0);
    g_assert_cmphex(pixel(&v, 10, 28), ==, 0);

    /* SGRAM fill of the first page of the depth buffer: 64x32 pixels */
    reg_write(&v, REG_BLT_COLOR, 0x5555);
    reg_write(&v, REG_BLT_DST_XY, 2 * PAGES << 16);
    reg_write(&v, REG_BLT_SIZE, 511);
    reg_write(&v, REG_BLT_COMMAND, BIT(31) | 3);
    reg_write(&v, REG_LFB_MODE, 2 << 6);
    g_assert_cmphex(pixel(&v, 63, 0), ==, 0x5555);
    g_assert_cmphex(pixel(&v, 64, 0), ==, 0xffff);
    g_assert_cmphex(pixel(&v, 63, 31), ==, 0x5555);
    g_assert_cmphex(pixel(&v, 0, 32), ==, 0xffff);

    /* Three quarters of each page of the second row are its first 24 lines */
    reg_write(&v, REG_BLT_COLOR, 0x3333);
    reg_write(&v, REG_BLT_DST_XY, (2 * PAGES + 10) << 16);
    reg_write(&v, REG_BLT_SIZE, 9 << 16 | 383);
    reg_write(&v, REG_BLT_COMMAND, BIT(31) | 3);
    g_assert_cmphex(pixel(&v, 63, 31), ==, 0x5555);
    g_assert_cmphex(pixel(&v, 0, 32), ==, 0x3333);
    g_assert_cmphex(pixel(&v, 639, 55), ==, 0x3333);
    g_assert_cmphex(pixel(&v, 0, 56), ==, 0xffff);
    g_assert_cmphex(pixel(&v, 639, 56), ==, 0xffff);
    voodoo_stop(&v);
}

/* Drivers find the size of the memory by looking for aliases */
static void test_memory_size(gconstpointer data)
{
    Voodoo v;
    int mb;

    for (mb = 1; mb <= 4; mb *= 2) {
        g_autofree char *opts = g_strdup_printf(",texmem=%d", mb);
        int i;

        voodoo_start(&v, data, opts);
        voodoo_mode(&v);
        texture_setup(&v, 10);
        for (i = 3; i >= 0; i--) {
            reg_write(&v, REG_TEX_BASE, i << 17);
            qpci_io_writel(v.dev, v.bar, TEXTURE, 0x11111111 * (i + 1));
        }
        for (i = 0; i < 4; i++) {
            reg_write(&v, REG_TEX_BASE, i << 17);
            reg_write(&v, REG_COLOR_PATH, CP_TEXTURE);
            triangle(&v, 0, 0, 4, 0, 0, 4);
            g_assert_cmphex(pixel(&v, 0, 0), ==, 0x1111 * (i % mb + 1));
        }
        voodoo_stop(&v);
    }
}

/* Whatever the guest writes, the device has to survive and to respond */
static void random_writes(const char *data, uint32_t seed)
{
    g_autoptr(GRand) rand = g_rand_new_with_seed(seed);
    Voodoo v;
    int i;

    voodoo_start(&v, data, "");
    voodoo_mode(&v);
    if (v.v2) {
        cmdfifo_setup(&v);
    }
    qpci_config_writel(v.dev, 0x40, 3);
    for (i = 0; i < 60000; i++) {
        uint32_t addr = g_rand_int(rand) & 0xfffffc;
        uint32_t val = g_rand_int(rand);

        switch (g_rand_int_range(rand, 0, 8)) {
        case 0:
            /* anywhere */
            break;
        case 1:
            /* small values reach other paths than random bits */
            val &= 0x3ff03ff;
            addr &= 0x3ffc;
            break;
        case 2:
            addr = REG_TRIANGLE_CMD;
            break;
        case 3:
            addr = g_rand_boolean(rand) ? REG_FASTFILL : REG_BLT_COMMAND;
            val |= BIT(31);
            break;
        case 4:
            addr = CMDFIFO | (addr & 0x3ffc);
            break;
        case 5:
            addr = REG_INIT0 + (addr & 0x3c);
            break;
        default:
            addr &= 0x3fc;
            break;
        }
        reg_write(&v, addr, val);
        if (i % 1000 == 0) {
            reg_read(&v, g_rand_int(rand) & 0x7ffffc);
            qtest_clock_step(v.qts, 5000000);
        }
    }
    reg_read(&v, REG_PIXELS_OUT);

    /*
     * An incomplete packet in the command FIFO keeps the card busy, until the
     * guest resets the graphics engine.
     */
    qpci_config_writel(v.dev, 0x40, 1);
    reg_write(&v, REG_INIT0, BIT(1));
    wait_idle(&v);

    /* It works after a reset */
    qtest_system_reset(v.qts);
    voodoo_stop(&v);
    voodoo_start(&v, data, "");
    voodoo_mode(&v);
    flat_triangle(&v, 0xffffff, 0, 0, 32);
    g_assert_cmphex(pixel(&v, 3, 3), ==, 0xffff);
    voodoo_stop(&v);
}

static void test_random(gconstpointer data)
{
    uint32_t seed;

    for (seed = 0; seed < (g_test_slow() ? 25 : 1); seed++) {
        random_writes(data, seed);
    }
}

/* A read must not take as long as it takes to draw all that is queued */
static void test_overload(gconstpointer data)
{
    Voodoo v;
    int64_t start;
    int i;

    voodoo_start(&v, data, ",render-threads=1");
    voodoo_mode(&v);
    texture_setup(&v, 10);
    reg_write(&v, REG_TEXTURE_MODE, 10 << 8 | TC_LOCAL | 0xe);
    reg_write(&v, REG_ALPHA_MODE, BIT(4) | 1 << 8 | 5 << 12);
    reg_write(&v, REG_COLOR_PATH, CP_TEXTURE);
    triangle(&v, 0, 0, 1300, 0, 0, 1300);
    for (i = 0; i < 20000; i++) {
        reg_write(&v, REG_TRIANGLE_CMD, 0);
    }
    start = g_get_monotonic_time();
    pixel(&v, 0, 0);
    g_assert_cmpint(g_get_monotonic_time() - start, <, 5 * G_USEC_PER_SEC);

    /* And it still draws */
    reg_write(&v, REG_ALPHA_MODE, 0);
    flat_triangle(&v, 0xff0000, 0, 0, 32);
    g_assert_cmphex(pixel(&v, 3, 3), ==, 0xf800);
    voodoo_stop(&v);
}

int main(int argc, char **argv)
{
    static const struct {
        const char *name;
        void (*fn)(gconstpointer data);
    } tests[] = {
        { "identify", test_identify },
        { "lfb", test_lfb },
        { "triangle", test_triangle },
        { "clip", test_clip },
        { "depth", test_depth },
        { "wbuffer", test_wbuffer },
        { "blend", test_blend },
        { "texture", test_texture },
        { "swap", test_swap },
        { "display", test_display },
        { "memory-size", test_memory_size },
        { "random", test_random },
        { "overload", test_overload },
    };
    static const char * const cards[] = { "voodoo", "voodoo2" };
    int i, j;

    g_test_init(&argc, &argv, NULL);
    for (i = 0; i < ARRAY_SIZE(cards); i++) {
        for (j = 0; j < ARRAY_SIZE(tests); j++) {
            g_autofree char *path = g_strdup_printf("/%s/%s", cards[i],
                                                    tests[j].name);

            qtest_add_data_func(path, cards[i], tests[j].fn);
        }
    }
    qtest_add_func("/voodoo2/cmdfifo", test_cmdfifo);
    qtest_add_func("/voodoo2/blit", test_blit);
    return g_test_run();
}
