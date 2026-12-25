/*
 * ATI Radeon 9700 (R300): 2D engine
 *
 * Fills, copies with any of the 256 raster operations, and transfers of
 * pixels or bitmaps that the CPU writes to registers or puts into packets.
 * Source and destination may be in video memory or anywhere on the bus.
 *
 * The scaler, lines and text of the chip's 2D engine are not implemented; the
 * drivers of the systems this card is for use the 3D engine instead.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "ati_r300.h"
#include "trace.h"

#define COORD(x)        sextract32(x, 0, 14)
#define PITCH_OFFSET(v, off, pitch) \
    do { \
        off = ((v) & 0x3fffff) << 10; \
        pitch = (((v) >> 22) & 0xff) * 64; \
    } while (0)

enum {
    BRUSH_8X8_MONO_FG_BG = 0,
    BRUSH_8X8_MONO_FG_LA = 1,
    BRUSH_8X8_COLOR = 10,
    BRUSH_SOLID = 13,
};

static unsigned datatype_bytes(uint32_t gmc)
{
    switch (GMC_DST_DATATYPE(gmc)) {
    case 2:                             /* palette, RGB332, Y8, RGB8 */
    case 7:
    case 8:
    case 9:
        return 1;
    case 3:                             /* 1555, 565, VYUY, YVYU, 4444 */
    case 4:
    case 11:
    case 12:
    case 15:
        return 2;
    case 6:                             /* 8888, AYUV */
    case 14:
        return 4;
    default:
        return 0;
    }
}

static uint32_t rop3(unsigned rop, uint32_t s, uint32_t d, uint32_t p)
{
    uint32_t r = 0;

    switch (rop) {
    case 0x00:
        return 0;
    case 0x55:
        return ~d;
    case 0x5a:
        return p ^ d;
    case 0x66:
        return s ^ d;
    case 0x88:
        return s & d;
    case 0xcc:
        return s;
    case 0xee:
        return s | d;
    case 0xf0:
        return p;
    case 0xff:
        return ~0u;
    }
    /* bit n of the code is the result for P, S, D = the bits of n */
    for (int i = 0; i < 8; i++) {
        if ((rop >> i) & 1) {
            r |= (i & 4 ? p : ~p) & (i & 2 ? s : ~s) & (i & 1 ? d : ~d);
        }
    }
    return r;
}

static bool rop_uses_src(unsigned rop)
{
    return ((rop >> 2) & 0x33) != (rop & 0x33);
}

static bool rop_uses_dst(unsigned rop)
{
    return ((rop >> 1) & 0x55) != (rop & 0x55);
}

static uint32_t get_pixel(const uint8_t *p, unsigned bpp)
{
    return bpp == 4 ? ldl_le_p(p) : bpp == 2 ? lduw_le_p(p) : *p;
}

static void put_pixel(uint8_t *p, unsigned bpp, uint32_t v)
{
    if (bpp == 4) {
        stl_le_p(p, v);
    } else if (bpp == 2) {
        stw_le_p(p, v);
    } else {
        *p = v;
    }
}

/* Rows of pixels; memory on the bus goes through a swapper. */
static bool read_row(ATIR300State *s, uint32_t addr, uint8_t *buf,
                     uint32_t len)
{
    uint32_t off, avail;

    if (ati_r300_to_vram(s, addr, &off, &avail)) {
        if (len > avail) {
            return false;
        }
        memcpy(buf, s->vram_ptr + off, len);
        return true;
    }
    if (!ati_r300_mc_read(s, addr, buf, len)) {
        return false;
    }
    ati_r300_swap_row(buf, addr, len,
                      r300_reg(&s->r3, R_GUI_SRC_SWAP_CNTL) & 3);
    return true;
}

static void write_row(ATIR300State *s, uint32_t addr, uint8_t *buf,
                      uint32_t len)
{
    uint32_t off, avail;

    if (ati_r300_to_vram(s, addr, &off, &avail)) {
        if (len <= avail) {
            memcpy(s->vram_ptr + off, buf, len);
            ati_r300_vram_written(s, off, len);
        }
        return;
    }
    ati_r300_swap_row(buf, addr, len,
                      r300_reg(&s->r3, R_GUI_DST_SWAP_CNTL) & 3);
    ati_r300_mc_write(s, addr, buf, len);
}

typedef struct Clip {
    int x0, y0, x1, y1;                 /* inclusive */
} Clip;

static Clip get_clip(ATIR300State *s)
{
    uint32_t br;

    if (s->d2.gmc & GMC_DST_CLIPPING) {
        uint32_t tl = r300_reg(&s->r3, R_SC_TOP_LEFT);

        br = r300_reg(&s->r3, R_SC_BOTTOM_RIGHT);
        return (Clip) { MAX(COORD(tl), 0), MAX(COORD(tl >> 16), 0),
                        COORD(br), COORD(br >> 16) };
    }
    br = r300_reg(&s->r3, R_DEFAULT_SC_BOTTOM_RIGHT);
    return (Clip) { 0, 0, COORD(br), COORD(br >> 16) };
}

/* The pattern for destination pixel x, y; false: leave the pixel alone. */
static bool brush(ATIR300State *s, unsigned type, unsigned bpp, int x, int y,
                  uint32_t *val)
{
    const uint32_t *data = &s->r3.regs[R_BRUSH_DATA0 / 4];
    uint32_t org = r300_reg(&s->r3, R_BRUSH_Y_X);
    unsigned bx = (x + (org & 7)) & 7, by = (y + ((org >> 8) & 7)) & 7;
    unsigned n = by * 8 + bx;
    bool lsb = s->d2.gmc & GMC_BYTE_LSB_TO_MSB;

    switch (type) {
    case BRUSH_8X8_MONO_FG_BG:
    case BRUSH_8X8_MONO_FG_LA:
        n = by * 8 + (lsb ? bx : 7 - bx);
        if ((data[n / 32] >> (n % 32)) & 1) {
            *val = r300_reg(&s->r3, R_DP_BRUSH_FRGD_CLR);
            return true;
        }
        *val = r300_reg(&s->r3, R_DP_BRUSH_BKGD_CLR);
        return type == BRUSH_8X8_MONO_FG_BG;
    case BRUSH_8X8_COLOR:
        *val = data[n * bpp / 4] >> (n * bpp % 4 * 8);
        return true;
    default:
        *val = r300_reg(&s->r3, R_DP_BRUSH_FRGD_CLR);
        return true;
    }
}

static void start_host_data(ATIR300State *s, unsigned bpp)
{
    ATIR3002D *d = &s->d2;
    Clip clip = get_clip(s);

    d->host = (ATIR300HostData) {
        .active = true,
        .dst_off = d->gmc & GMC_DST_PITCH_OFFSET_CNTL ? d->dst_off
                                                      : d->default_off,
        .dst_pitch = d->gmc & GMC_DST_PITCH_OFFSET_CNTL ? d->dst_pitch
                                                        : d->default_pitch,
        .bpp = bpp,
        .x = d->dst_x,
        .y = d->dst_y,
        .width = d->width,
        .height = d->height,
        .clip = { clip.x0, clip.y0, clip.x1, clip.y1 },
        .gmc = d->gmc,
        .fg = r300_reg(&s->r3, R_DP_SRC_FRGD_CLR),
        .bg = r300_reg(&s->r3, R_DP_SRC_BKGD_CLR),
        .write_mask = d->gmc & GMC_WR_MSK_DIS ?
                      ~0u : r300_reg(&s->r3, R_DP_WRITE_MASK),
        .swap = r300_reg(&s->r3, R_RBBM_GUICNTL) & 3,
        .big_endian = d->host_big_endian,
    };
}

/* Carry out the operation the registers describe. */
static void blt(ATIR300State *s)
{
    ATIR3002D *d = &s->d2;
    unsigned bpp = datatype_bytes(d->gmc), rop = GMC_ROP3(d->gmc);
    unsigned btype = GMC_BRUSH_DATATYPE(d->gmc);
    unsigned source = GMC_SRC_SOURCE(d->gmc);
    bool src_po = d->gmc & GMC_SRC_PITCH_OFFSET_CNTL;
    bool dst_po = d->gmc & GMC_DST_PITCH_OFFSET_CNTL;
    uint32_t src_off = src_po ? d->src_off : d->default_off;
    uint32_t src_pitch = src_po ? d->src_pitch : d->default_pitch;
    uint32_t dst_off = dst_po ? d->dst_off : d->default_off;
    uint32_t dst_pitch = dst_po ? d->dst_pitch : d->default_pitch;
    uint32_t wmask = d->gmc & GMC_WR_MSK_DIS ?
                     ~0u : r300_reg(&s->r3, R_DP_WRITE_MASK);
    uint32_t pat = r300_reg(&s->r3, R_DP_BRUSH_FRGD_CLR), len;
    bool use_src = rop_uses_src(rop), use_dst, solid;
    int x0 = d->dst_x, y0 = d->dst_y, sx, sy, w, h;
    uint8_t *src = s->line[0], *dst = s->line[1];
    Clip clip = get_clip(s);

    d->host.active = false;
    if (!bpp || !d->width || !d->height) {
        return;
    }
    trace_ati_r300_blt(d->gmc, src_off, d->src_x, d->src_y, dst_off, d->dst_x,
                       d->dst_y, d->width, d->height);
    if (use_src && source != SRC_SOURCE_MEMORY) {
        start_host_data(s, bpp);
        return;
    }
    if (use_src && GMC_SRC_DATATYPE(d->gmc) != SRC_COLOR) {
        qemu_log_mask(LOG_UNIMP, "ati-r300: bitmap from memory\n");
        return;
    }

    w = MIN(x0 + (int)d->width - 1, clip.x1) + 1;
    h = MIN(y0 + (int)d->height - 1, clip.y1) + 1;
    x0 = MAX(x0, clip.x0);
    y0 = MAX(y0, clip.y0);
    w -= x0;
    h -= y0;
    sx = d->src_x + x0 - d->dst_x;
    sy = d->src_y + y0 - d->dst_y;
    if (w <= 0 || h <= 0 || (use_src && (sx < 0 || sy < 0)) ||
        !ati_r300_spend(s, w * h)) {
        return;
    }
    len = w * bpp;
    solid = btype != BRUSH_8X8_MONO_FG_BG && btype != BRUSH_8X8_MONO_FG_LA &&
            btype != BRUSH_8X8_COLOR;
    if ((rop >> 4) == (rop & 0xf)) {
        solid = true;                   /* no pattern in this operation */
    }
    use_dst = rop_uses_dst(rop) || wmask != ~0u || !solid;

    ati_r300_finish(s);
    for (int i = 0; i < h; i++) {
        /* bottom up if the source would be overwritten before it is read */
        int row = use_src && src_off == dst_off && sy < y0 ? h - 1 - i : i;
        uint32_t daddr = dst_off + (y0 + row) * dst_pitch + x0 * bpp;
        uint32_t saddr = src_off + (sy + row) * src_pitch + sx * bpp;
        int y = y0 + row;

        if (use_src && !read_row(s, saddr, src, len)) {
            continue;
        }
        if (use_dst && !read_row(s, daddr, dst, len)) {
            continue;
        }
        if (rop == 0xcc && !use_dst) {
            write_row(s, daddr, src, len);
            continue;
        }
        for (int x = 0; x < w; x++) {
            uint32_t sv = use_src ? get_pixel(src + x * bpp, bpp) : 0;
            uint32_t dv = use_dst ? get_pixel(dst + x * bpp, bpp) : 0;

            if (!solid && !brush(s, btype, bpp, x0 + x, y, &pat)) {
                continue;
            }
            sv = rop3(rop, sv, dv, pat);
            put_pixel(dst + x * bpp, bpp, (sv & wmask) | (dv & ~wmask));
        }
        write_row(s, daddr, dst, len);
    }
}

/* ---- pixels from the CPU ---- */

static void host_pixel(ATIR300State *s, uint32_t val, bool transparent)
{
    ATIR300HostData *h = &s->d2.host;
    int x = h->x + h->col, y = h->y + h->row;

    if (!transparent && x >= h->clip[0] && x <= h->clip[2] &&
        y >= h->clip[1] && y <= h->clip[3]) {
        uint32_t addr = h->dst_off + y * h->dst_pitch + x * h->bpp;
        unsigned rop = GMC_ROP3(h->gmc);
        uint8_t buf[4];

        if (rop != 0xcc || h->write_mask != ~0u) {
            uint32_t old, pat = r300_reg(&s->r3, R_DP_BRUSH_FRGD_CLR);

            if (!read_row(s, addr, buf, h->bpp)) {
                memset(buf, 0, sizeof(buf));
            }
            old = get_pixel(buf, h->bpp);
            val = (rop3(rop, val, old, pat) & h->write_mask) |
                  (old & ~h->write_mask);
        }
        put_pixel(buf, h->bpp, val);
        write_row(s, addr, buf, h->bpp);
    }
    if (++h->col == h->width) {
        h->col = 0;
        if (++h->row == h->height) {
            h->active = false;
        }
    }
}

static void host_data(ATIR300State *s, uint32_t val)
{
    ATIR300HostData *h = &s->d2.host;
    unsigned type = GMC_SRC_DATATYPE(h->gmc);

    if (!h->active) {
        return;
    }
    ati_r300_finish(s);
    if (type == SRC_COLOR) {
        /* one swap by the size of a pixel, another one for the dwords */
        if (h->big_endian && h->bpp > 1) {
            val = r300_swap32(val, h->bpp == 4 ? 2 : 1);
        }
        val = r300_swap32(val, h->swap);
        for (unsigned i = 0; i < 4 && h->active; i += h->bpp) {
            host_pixel(s, h->bpp == 4 ? val : val >> (8 * i), false);
        }
        return;
    }
    val = r300_swap32(val, h->swap);
    for (unsigned i = 0; i < 32 && h->active; i++) {
        unsigned bit = h->gmc & GMC_BYTE_LSB_TO_MSB ? i : i ^ 7;
        bool on = (val >> bit) & 1;
        int row = h->row;

        host_pixel(s, on ? h->fg : h->bg, !on && type == SRC_MONO_FG_LA);
        if (h->active && h->row != row) {
            /* a new row starts with the next dword, or the next byte */
            if (GMC_SRC_SOURCE(h->gmc) != SRC_SOURCE_HOST_BYTE) {
                break;
            }
            i |= 7;
        }
    }
}

/* ---- registers ---- */

static void set_gmc(ATIR300State *s, uint32_t val)
{
    s->d2.gmc = val;
}

/* False: not a register of the 2D engine, or one that is just storage. */
bool ati_r300_2d_reg_write(ATIR300State *s, uint32_t reg, uint32_t val)
{
    ATIR3002D *d = &s->d2;
    uint32_t *regs = s->r3.regs;

    switch (reg) {
    case R_SRC_PITCH_OFFSET:
        PITCH_OFFSET(val, d->src_off, d->src_pitch);
        break;
    case R_DST_PITCH_OFFSET:
    case R_DST_PITCH_OFFSET_C:
        PITCH_OFFSET(val, d->dst_off, d->dst_pitch);
        break;
    case R_DEFAULT_PITCH_OFFSET:
        PITCH_OFFSET(val, d->default_off, d->default_pitch);
        break;
    case R_SRC_OFFSET:
        d->src_off = val & ~0xfu;
        break;
    case R_SRC_PITCH:
        d->src_pitch = val & 0x3fff;
        break;
    case R_DST_OFFSET:
        d->dst_off = val & ~0xfu;
        break;
    case R_DST_PITCH:
        d->dst_pitch = val & 0x3fff;
        break;
    case R_SRC_X:
        d->src_x = COORD(val);
        break;
    case R_SRC_Y:
        d->src_y = COORD(val);
        break;
    case R_DST_X:
        d->dst_x = COORD(val);
        break;
    case R_DST_Y:
        d->dst_y = COORD(val);
        break;
    case R_SRC_X_Y:
        d->src_x = COORD(val >> 16);
        d->src_y = COORD(val);
        break;
    case R_SRC_Y_X:
        d->src_x = COORD(val);
        d->src_y = COORD(val >> 16);
        break;
    case R_DST_X_Y:
        d->dst_x = COORD(val >> 16);
        d->dst_y = COORD(val);
        break;
    case R_DST_Y_X:
        d->dst_x = COORD(val);
        d->dst_y = COORD(val >> 16);
        break;
    case R_DST_HEIGHT:
        d->height = val & 0x3fff;
        break;
    case R_DST_HEIGHT_Y:
        d->dst_y = COORD(val);
        d->height = (val >> 16) & 0x3fff;
        break;
    /* the registers that start an operation */
    case R_DST_WIDTH:
        d->width = val & 0x3fff;
        blt(s);
        break;
    case R_DST_WIDTH_X:
        d->dst_x = COORD(val);
        d->width = (val >> 16) & 0x3fff;
        blt(s);
        break;
    case R_DST_WIDTH_HEIGHT:
        d->width = (val >> 16) & 0x3fff;
        d->height = val & 0x3fff;
        blt(s);
        break;
    case R_DST_HEIGHT_WIDTH:
        d->width = val & 0x3fff;
        d->height = (val >> 16) & 0x3fff;
        blt(s);
        break;
    case R_DP_GUI_MASTER_CNTL:
    case R_DP_GUI_MASTER_CNTL_C:
        set_gmc(s, val);
        break;
    case R_DP_DATATYPE:
        /* the same fields as in DP_GUI_MASTER_CNTL, elsewhere */
        d->gmc = deposit32(d->gmc, 8, 4, val);
        d->gmc = deposit32(d->gmc, 4, 4, val >> 8);
        d->gmc = deposit32(d->gmc, 12, 2, val >> 16);
        d->gmc = deposit32(d->gmc, 14, 1, val >> 30);
        d->host_big_endian = val & DP_HOST_BIG_ENDIAN_EN;
        break;
    case R_DP_MIX:
        d->gmc = deposit32(d->gmc, 16, 8, val >> 16);
        d->gmc = deposit32(d->gmc, 24, 3, val >> 8);
        break;
    case R_SC_TOP_LEFT_C:
        regs[R_SC_TOP_LEFT / 4] = val;
        break;
    case R_SC_BOTTOM_RIGHT_C:
        regs[R_SC_BOTTOM_RIGHT / 4] = val;
        break;
    case R_SC_LEFT:
        regs[R_SC_TOP_LEFT / 4] =
            deposit32(regs[R_SC_TOP_LEFT / 4], 0, 16, val);
        break;
    case R_SC_TOP:
        regs[R_SC_TOP_LEFT / 4] =
            deposit32(regs[R_SC_TOP_LEFT / 4], 16, 16, val);
        break;
    case R_SC_RIGHT:
        regs[R_SC_BOTTOM_RIGHT / 4] =
            deposit32(regs[R_SC_BOTTOM_RIGHT / 4], 0, 16, val);
        break;
    case R_SC_BOTTOM:
        regs[R_SC_BOTTOM_RIGHT / 4] =
            deposit32(regs[R_SC_BOTTOM_RIGHT / 4], 16, 16, val);
        break;
    case R_HOST_DATA0 ... R_HOST_DATA7:
        host_data(s, val);
        break;
    case R_HOST_DATA_LAST:
        host_data(s, val);
        d->host.active = false;
        break;
    default:
        return false;
    }
    return true;
}

bool ati_r300_2d_reg_read(ATIR300State *s, uint32_t reg, uint32_t *val)
{
    const ATIR3002D *d = &s->d2;

    switch (reg) {
    case R_SRC_PITCH_OFFSET:
        *val = d->src_off >> 10 | d->src_pitch / 64 << 22;
        break;
    case R_DST_PITCH_OFFSET:
        *val = d->dst_off >> 10 | d->dst_pitch / 64 << 22;
        break;
    case R_DEFAULT_PITCH_OFFSET:
        *val = d->default_off >> 10 | d->default_pitch / 64 << 22;
        break;
    case R_SRC_OFFSET:
        *val = d->src_off;
        break;
    case R_SRC_PITCH:
        *val = d->src_pitch;
        break;
    case R_DST_OFFSET:
        *val = d->dst_off;
        break;
    case R_DST_PITCH:
        *val = d->dst_pitch;
        break;
    case R_DP_GUI_MASTER_CNTL:
        *val = d->gmc;
        break;
    case R_DP_DATATYPE:
        *val = extract32(d->gmc, 8, 4) | extract32(d->gmc, 4, 4) << 8 |
               extract32(d->gmc, 12, 2) << 16 | extract32(d->gmc, 14, 1) << 30 |
               (d->host_big_endian ? DP_HOST_BIG_ENDIAN_EN : 0);
        break;
    case R_DP_MIX:
        *val = extract32(d->gmc, 16, 8) << 16 | extract32(d->gmc, 24, 3) << 8;
        break;
    default:
        return false;
    }
    return true;
}

/* ---- packets ---- */

/*
 * What follows DP_GUI_MASTER_CNTL in a packet depends on its bits. Returns
 * the number of dwords used, the first one included.
 */
static uint32_t packet_setup(ATIR300State *s, const uint32_t *d, uint32_t n)
{
    uint32_t i = 1, gmc = d[0];

    set_gmc(s, gmc);
    if ((gmc & GMC_SRC_PITCH_OFFSET_CNTL) && i < n) {
        ati_r300_2d_reg_write(s, R_SRC_PITCH_OFFSET, d[i++]);
    }
    if ((gmc & GMC_DST_PITCH_OFFSET_CNTL) && i < n) {
        ati_r300_2d_reg_write(s, R_DST_PITCH_OFFSET, d[i++]);
    }
    if (gmc & GMC_SRC_CLIPPING) {
        i++;                            /* not used by any of them */
    }
    if ((gmc & GMC_DST_CLIPPING) && i + 1 < n) {
        s->r3.regs[R_SC_TOP_LEFT / 4] = d[i++];
        s->r3.regs[R_SC_BOTTOM_RIGHT / 4] = d[i++];
    }
    return i;
}

/* Source x and y, destination x and y, width and height; x is on top. */
static void packet_copy(ATIR300State *s, const uint32_t *d)
{
    ATIR3002D *e = &s->d2;

    e->src_x = COORD(d[0] >> 16);
    e->src_y = COORD(d[0]);
    e->dst_x = COORD(d[1] >> 16);
    e->dst_y = COORD(d[1]);
    e->width = (d[2] >> 16) & 0x3fff;
    e->height = d[2] & 0x3fff;
    blt(s);
}

static void packet_paint(ATIR300State *s, const uint32_t *d, uint32_t n)
{
    ATIR3002D *e = &s->d2;
    uint32_t i = packet_setup(s, d, n);

    if (i < n) {
        s->r3.regs[R_DP_BRUSH_FRGD_CLR / 4] = d[i++];
    }
    /* an inline 8x8 pattern: two dwords and its origin */
    if ((d[0] & GMC_LD_BRUSH_Y_X) && n - i >= 5) {
        s->r3.regs[R_BRUSH_DATA0 / 4] = d[i++];
        s->r3.regs[R_BRUSH_DATA0 / 4 + 1] = d[i++];
        s->r3.regs[R_BRUSH_Y_X / 4] = d[i++];
    }
    for (; i + 1 < n; i += 2) {
        /* top left and bottom right, x at the bottom */
        e->dst_x = COORD(d[i]);
        e->dst_y = COORD(d[i] >> 16);
        e->width = MAX(COORD(d[i + 1]) - e->dst_x, 0);
        e->height = MAX(COORD(d[i + 1] >> 16) - e->dst_y, 0);
        blt(s);
    }
}

static void packet_paint_multi(ATIR300State *s, const uint32_t *d, uint32_t n)
{
    ATIR3002D *e = &s->d2;
    uint32_t i = packet_setup(s, d, n);

    if (i < n) {
        s->r3.regs[R_DP_BRUSH_FRGD_CLR / 4] = d[i++];
    }
    for (; i + 1 < n; i += 2) {
        e->dst_x = COORD(d[i] >> 16);
        e->dst_y = COORD(d[i]);
        e->width = (d[i + 1] >> 16) & 0x3fff;
        e->height = d[i + 1] & 0x3fff;
        blt(s);
    }
}

static void packet_host_data(ATIR300State *s, const uint32_t *d, uint32_t n)
{
    ATIR3002D *e = &s->d2;
    uint32_t i = packet_setup(s, d, n);

    /* foreground, background, position, size, number of dwords, data */
    if (n < i + 5) {
        return;
    }
    s->r3.regs[R_DP_SRC_FRGD_CLR / 4] = d[i++];
    s->r3.regs[R_DP_SRC_BKGD_CLR / 4] = d[i++];
    e->dst_x = COORD(d[i]);
    e->dst_y = COORD(d[i++] >> 16);
    e->width = d[i] & 0x3fff;
    e->height = (d[i++] >> 16) & 0x3fff;
    i++;
    blt(s);
    while (i < n && e->host.active) {
        host_data(s, d[i++]);
    }
    e->host.active = false;
}

bool ati_r300_2d_packet(ATIR300State *s, unsigned op, const uint32_t *d,
                        uint32_t n)
{
    uint32_t i;

    switch (op) {
    case P3_CNTL_PAINT:
        packet_paint(s, d, n);
        return true;
    case P3_CNTL_PAINT_MULTI:
        packet_paint_multi(s, d, n);
        return true;
    case P3_CNTL_BITBLT:
    case P3_CNTL_BITBLT_MULTI:
        for (i = packet_setup(s, d, n); i + 2 < n; i += 3) {
            packet_copy(s, d + i);
        }
        return true;
    case P3_BITBLT_RECT:
        if (n >= 3) {
            packet_copy(s, d);
        }
        return true;
    case P3_CNTL_HOSTDATA_BLT:
        packet_host_data(s, d, n);
        return true;
    default:
        return false;
    }
}

/* ---- */

void ati_r300_2d_reset(ATIR300State *s)
{
    memset(&s->d2, 0, sizeof(s->d2));
    s->r3.regs[R_DEFAULT_SC_BOTTOM_RIGHT / 4] = 0x1fff1fff;
}

/* Is this state one the engine can be in? For incoming migration. */
bool ati_r300_2d_valid(ATIR300State *s)
{
    const ATIR3002D *d = &s->d2;
    const ATIR300HostData *h = &d->host;

    if (d->width > 0x3fff || d->height > 0x3fff ||
        ABS(d->src_x) > 0x3fff || ABS(d->src_y) > 0x3fff ||
        ABS(d->dst_x) > 0x3fff || ABS(d->dst_y) > 0x3fff) {
        return false;
    }
    return !h->active ||
           ((h->bpp == 1 || h->bpp == 2 || h->bpp == 4) &&
            h->col >= 0 && h->col < h->width && h->width <= 0x3fff &&
            h->row >= 0 && h->row < h->height && h->height <= 0x3fff &&
            ABS(h->x) <= 0x3fff && ABS(h->y) <= 0x3fff);
}
