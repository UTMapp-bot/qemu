/*
 * QEMU ATI Radeon R100 emulation: 2D engine
 *
 * Copyright (c) 2019 BALATON Zoltan
 * Copyright (c) 2026 RetroBoot contributors
 * Copyright (c) 2026 Bruno Castelló
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Copies and solid fills are done row by row. Everything else goes through a
 * loop that handles one pixel at a time: any ROP3, brushes, monochrome
 * sources, the colour compare and the write mask.
 *
 * Pixels have the byte order of the memory. For the VRAM that is the one that
 * the CPU has written them in. Colours from registers are converted to it.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "ati_r100.h"
#include "ati_regs.h"
#include "trace.h"

typedef enum ATISource {
    SRC_NONE,
    SRC_VRAM,
    SRC_MEMORY_MONO,
    SRC_HOST,
    SRC_HOST_MONO,
} ATISource;

typedef enum ATIBrush {
    BRUSH_MONO = 0,             /* 8x8 */
    BRUSH_MONO_TRANSPARENT = 1,
    BRUSH_COLOR = 10,           /* 8x8 */
    BRUSH_COLOR_ROW = 11,       /* 8x1 */
    BRUSH_COLOR_COLUMN = 12,    /* 1x8 */
    BRUSH_NONE = 15,
} ATIBrush;

/* CLR_CMP_CNTL: which pixels to compare */
typedef enum ATICompare {
    COMPARE_DST,
    COMPARE_SRC,
    COMPARE_BOTH,
    /* Swap two colours, the highlighting of QuickDraw */
    COMPARE_HILITE,
} ATICompare;

typedef struct ATIRect {
    int x, y, w, h;
} ATIRect;

struct ATIR100Blit {
    unsigned int bypp;
    bool big_endian;            /* the destination */
    bool swap_source;           /* the source has the other byte order */
    uint8_t rop;
    ATIRect dst;
    ATIRect clip;
    uint32_t dst_addr, dst_stride;

    ATISource source;
    int src_x, src_y;
    uint32_t src_addr, src_stride;
    const uint8_t *host_data;
    bool lsb_first;
    bool rows_aligned;          /* rows of host data start with a new byte */
    bool src_transparent;       /* leave out the background */
    uint32_t src_fg, src_bg;

    ATIBrush brush;
    uint32_t brush_fg, brush_bg;
    uint8_t brush_mono[8];
    uint32_t brush_color[64];

    uint32_t write_mask;
    bool compare;
    ATICompare compare_mode;
    unsigned int compare_src_fn, compare_dst_fn;
    uint32_t compare_src, compare_dst, compare_mask;
};
typedef struct ATIR100Blit ATIR100Blit;

static unsigned int bytes_per_pixel(uint32_t datatype)
{
    switch (datatype & DP_DST_DATATYPE) {
    case DST_8BPP:
    case 7:
    case 8:
        return 1;
    case DST_15BPP:
    case DST_16BPP:
    case 15:
        return 2;
    case DST_24BPP:
        return 3;
    case DST_32BPP:
        return 4;
    default:
        return 0;
    }
}

static uint32_t load_pixel(const uint8_t *p, unsigned int bypp)
{
    return bypp == 3 ? p[0] | p[1] << 8 | p[2] << 16 : ldn_he_p(p, bypp);
}

static void store_pixel(uint8_t *p, unsigned int bypp, uint32_t value)
{
    if (bypp == 3) {
        p[0] = value;
        p[1] = value >> 8;
        p[2] = value >> 16;
    } else {
        stn_he_p(p, bypp, value);
    }
}

static uint32_t color_to_vram(const ATIR100Blit *b, uint32_t value)
{
    if (b->bypp == 4) {
        return b->big_endian ? cpu_to_be32(value) : cpu_to_le32(value);
    }
    if (b->bypp == 2) {
        return b->big_endian ? cpu_to_be16(value) : cpu_to_le16(value);
    }
    return b->bypp == 3 ? value & 0xffffff : value & 0xff;
}

static bool rop_uses_source(uint8_t rop)
{
    return ((rop >> 2) ^ rop) & 0x33;
}

static bool rop_uses_brush(uint8_t rop)
{
    return ((rop >> 4) ^ rop) & 0x0f;
}

static uint32_t rop3(uint8_t rop, uint32_t p, uint32_t s, uint32_t d)
{
    uint32_t result = 0;

    /* The common ones */
    switch (rop) {
    case 0xcc:
        return s;
    case 0xf0:
        return p;
    case 0x55:
        return ~d;
    case 0x5a:
        return p ^ d;
    case 0x66:
        return s ^ d;
    case 0x88:
        return s & d;
    case 0xee:
        return s | d;
    case 0xb8:
        return (p & ~s) | (d & s);
    case 0xe2:
        return (p & s) | (d & ~s);
    }
    for (int i = 0; i < 8; i++) {
        if (rop & BIT(i)) {
            result |= (i & 4 ? p : ~p) & (i & 2 ? s : ~s) & (i & 1 ? d : ~d);
        }
    }
    return result;
}

/* Does the CPU see this memory with the bytes of a pixel swapped? */
static bool is_big_endian(ATIVGAState *s, uint32_t addr)
{
    uint64_t offset;

    return ati_mem_vram(s, addr, 1, &offset) &&
           ati_r100_cpu_swap(s, offset) != 0;
}

static bool blit_setup(ATIVGAState *s, ATIR100Blit *b)
{
    const uint32_t *regs = s->r100->regs;
    uint32_t compare = regs[CLR_CMP_CNTL / 4];
    uint32_t datatype = s->regs.dp_datatype;
    uint32_t source = s->regs.dp_mix & DP_SRC_SOURCE;
    bool left_to_right = s->regs.dp_cntl & DST_X_LEFT_TO_RIGHT;
    bool top_to_bottom = s->regs.dp_cntl & DST_Y_TOP_TO_BOTTOM;
    int back_x, back_y;

    memset(b, 0, sizeof(*b));
    b->bypp = bytes_per_pixel(datatype);
    if (!b->bypp) {
        qemu_log_mask(LOG_UNIMP, "ati: 2D datatype %u\n",
                      datatype & DP_DST_DATATYPE);
        return false;
    }
    b->rop = s->regs.dp_mix >> 16;
    b->dst_addr = ati_mem_2d_addr(s, s->regs.dst_offset);
    b->dst_stride = s->regs.dst_pitch;
    /* Only the VRAM has the byte order of the CPU */
    b->big_endian = is_big_endian(s, b->dst_addr);

    /* The coordinates are those of the corner where the engine starts */
    b->dst.w = s->regs.dst_width;
    b->dst.h = s->regs.dst_height;
    back_x = left_to_right ? 0 : b->dst.w - 1;
    back_y = top_to_bottom ? 0 : b->dst.h - 1;
    b->dst.x = (int)s->regs.dst_x - back_x;
    b->dst.y = (int)s->regs.dst_y - back_y;
    b->src_x = (int)s->regs.src_x - back_x;
    b->src_y = (int)s->regs.src_y - back_y;

    /* Unlike on the Rage 128, the right and bottom are outside */
    b->clip.x = s->regs.sc_left;
    b->clip.y = s->regs.sc_top;
    b->clip.w = s->regs.sc_right - s->regs.sc_left;
    b->clip.h = s->regs.sc_bottom - s->regs.sc_top;

    b->src_addr = ati_mem_2d_addr(s, s->regs.src_offset);
    b->src_stride = s->regs.src_pitch;
    /* Pixels in system memory have the byte order of the chip */
    b->swap_source = (b->bypp == 2 || b->bypp == 4) &&
                     is_big_endian(s, b->src_addr) != b->big_endian;
    b->lsb_first = datatype & DP_BYTE_PIX_ORDER;
    b->src_transparent = (datatype & DP_SRC_DATATYPE) == SRC_MONO_FRGD;
    b->src_fg = color_to_vram(b, s->regs.dp_src_frgd_clr);
    b->src_bg = color_to_vram(b, s->regs.dp_src_bkgd_clr);
    if (source == DP_SRC_RECT) {
        b->source = (datatype & DP_SRC_DATATYPE) == SRC_COLOR ?
                    SRC_VRAM : SRC_MEMORY_MONO;
    } else if (source == DP_SRC_HOST || source == DP_SRC_HOST_BYTEALIGN) {
        b->source = (datatype & DP_SRC_DATATYPE) == SRC_COLOR ?
                    SRC_HOST : SRC_HOST_MONO;
        b->swap_source = false;
    }
    b->rows_aligned = source == DP_SRC_HOST_BYTEALIGN;

    b->brush = (datatype & DP_BRUSH_DATATYPE) >> 8;
    b->brush_fg = color_to_vram(b, s->regs.dp_brush_frgd_clr);
    b->brush_bg = color_to_vram(b, s->regs.dp_brush_bkgd_clr);
    for (int i = 0; i < 8; i++) {
        b->brush_mono[i] = extract32(regs[BRUSH_DATA0 / 4 + i / 4],
                                     i % 4 * 8, 8);
    }
    if (b->brush >= BRUSH_COLOR && b->brush <= BRUSH_COLOR_COLUMN) {
        for (int i = 0; i < (b->brush == BRUSH_COLOR ? 64 : 8); i++) {
            uint32_t value = 0;

            for (int j = 0; j < b->bypp; j++) {
                int byte = i * b->bypp + j;

                value |= extract32(regs[BRUSH_DATA0 / 4 + byte / 4],
                                   byte % 4 * 8, 8) << j * 8;
            }
            b->brush_color[i] = color_to_vram(b, value);
        }
    }

    b->write_mask = 0xffffffff;
    if (!(s->regs.dp_gui_master_cntl & GMC_WRITE_MASK_SET)) {
        b->write_mask = color_to_vram(b, s->regs.dp_write_mask);
        if (b->write_mask == color_to_vram(b, 0xffffffff)) {
            b->write_mask = 0xffffffff;
        }
    }

    /*
     * GMC_DST_CLR_CMP_FCN_CLEAR turns off the compare, but not the
     * highlighting: Mac OS 9 uses it with this bit set.
     */
    b->compare_mode = extract32(compare, 24, 2);
    b->compare_src_fn = extract32(compare, 0, 3);
    b->compare_dst_fn = extract32(compare, 8, 3);
    b->compare = b->compare_mode == COMPARE_HILITE ||
                 (!(regs[DP_GUI_MASTER_CNTL / 4] & GMC_DST_CLR_CMP_FCN_CLEAR) &&
                  (b->compare_src_fn || b->compare_dst_fn));
    b->compare_src = color_to_vram(b, regs[CLR_CMP_CLR_SRC / 4]);
    b->compare_dst = color_to_vram(b, regs[CLR_CMP_CLR_DST / 4]);
    b->compare_mask = color_to_vram(b, regs[CLR_CMP_MASK / 4]);
    return true;
}

/*
 * The memory of a rectangle. The VRAM is accessed directly, for system memory
 * there is a copy. Everything that a blit accesses has to go through this.
 */
typedef struct ATIArea {
    uint32_t addr;
    uint64_t len;               /* from the first pixel to the last one */
    uint32_t row_len, stride;
    int rows;
    uint8_t *data;
    bool is_copy;
    uint64_t vram_offset;
} ATIArea;

/* Enough for 2048x2048 pixels */
#define AREA_COPY_MAX (16 * MiB)

static bool area_get(ATIVGAState *s, uint32_t addr, uint32_t stride,
                     const ATIRect *r, unsigned int bits, bool read,
                     ATIArea *a)
{
    uint64_t first, last, start, contiguous;

    if (r->x < 0 || r->y < 0 || r->w <= 0 || r->h <= 0 || !stride) {
        return false;
    }
    first = (uint64_t)r->x * bits / 8;
    last = DIV_ROUND_UP(((uint64_t)r->x + r->w) * bits, 8);
    /* Mac OS 9 has rows that are up to a dword longer than the pitch */
    if (last > stride + 4) {
        return false;
    }
    start = addr + (uint64_t)r->y * stride + first;
    a->row_len = last - first;
    a->stride = stride;
    a->rows = r->h;
    a->len = (uint64_t)(r->h - 1) * stride + a->row_len;
    if (start + a->len > 4 * GiB) {
        return false;
    }
    a->addr = start;

    a->is_copy = false;
    if (ati_mem_vram(s, start, a->len, &a->vram_offset)) {
        a->data = s->vga.vram_ptr + a->vram_offset;
        return true;
    }
    if (ati_mem_translate(s, start, &a->vram_offset, &contiguous) !=
        ATI_MEM_BUS || a->len > AREA_COPY_MAX) {
        return false;
    }
    a->is_copy = true;
    a->data = g_malloc(a->len);
    for (int y = 0; read && y < a->rows; y++) {
        ati_mem_read(s, a->addr + y * stride, a->data + (size_t)y * stride,
                     a->row_len);
    }
    return true;
}

static void area_put(ATIVGAState *s, ATIArea *a, bool written)
{
    if (!a->is_copy) {
        if (written) {
            memory_region_set_dirty(&s->vga.vram, a->vram_offset, a->len);
        }
        return;
    }
    for (int y = 0; written && y < a->rows; y++) {
        ati_mem_write(s, a->addr + y * a->stride,
                      a->data + (size_t)y * a->stride, a->row_len);
    }
    g_free(a->data);
}

static uint32_t brush_pixel(const ATIR100Blit *b, int x, int y,
                            bool *transparent)
{
    bool set;

    switch (b->brush) {
    case BRUSH_MONO:
    case BRUSH_MONO_TRANSPARENT:
        set = b->brush_mono[y & 7] >> (b->lsb_first ? x & 7 : 7 - (x & 7)) & 1;
        *transparent = !set && b->brush == BRUSH_MONO_TRANSPARENT;
        return set ? b->brush_fg : b->brush_bg;
    case BRUSH_COLOR:
        return b->brush_color[(y & 7) * 8 + (x & 7)];
    case BRUSH_COLOR_ROW:
        return b->brush_color[x & 7];
    case BRUSH_COLOR_COLUMN:
        return b->brush_color[y & 7];
    case BRUSH_NONE:
        return 0;
    default:
        return b->brush_fg;
    }
}

/* Returns true if the pixel must stay as it is */
static bool compare_pixel(unsigned int fn, uint32_t value, uint32_t color,
                          uint32_t mask)
{
    switch (fn) {
    case 1:
        return true;
    case 4:
        return (value & mask) == (color & mask);
    case 5:
        return (value & mask) != (color & mask);
    default:
        return false;
    }
}

/* Returns false if the pixel must stay as it is */
static bool blit_pixel(const ATIR100Blit *b, uint32_t src, uint32_t brush,
                       uint32_t dst, uint32_t *result)
{
    uint32_t mask = b->compare_mask;

    *result = rop3(b->rop, brush, src, dst);
    if (b->compare && b->compare_mode == COMPARE_HILITE) {
        if ((dst & mask) == (b->compare_dst & mask)) {
            *result = b->compare_src;
        } else if ((dst & mask) == (b->compare_src & mask)) {
            *result = b->compare_dst;
        } else {
            return false;
        }
    } else if (b->compare) {
        if (b->compare_mode != COMPARE_DST &&
            compare_pixel(b->compare_src_fn, src, b->compare_src, mask)) {
            return false;
        }
        if (b->compare_mode != COMPARE_SRC &&
            compare_pixel(b->compare_dst_fn, dst, b->compare_dst, mask)) {
            return false;
        }
    }
    *result = (*result & b->write_mask) | (dst & ~b->write_mask);
    return true;
}

/* The source starts at the bit first_bit of src, which is NULL without one */
static void blit_slow(const ATIR100Blit *b, const ATIRect *dst,
                      uint8_t *dst_data, const uint8_t *src,
                      uint32_t src_stride, int first_bit)
{
    bool is_mono = b->source == SRC_MEMORY_MONO || b->source == SRC_HOST_MONO;
    bool uses_brush = rop_uses_brush(b->rop);
    g_autofree uint8_t *copy = NULL;

    if (src && b->source == SRC_VRAM) {
        /* The areas can overlap */
        size_t row_len = dst->w * b->bypp;

        copy = g_malloc(row_len * dst->h);
        for (int y = 0; y < dst->h; y++) {
            memcpy(copy + y * row_len, src + (size_t)y * src_stride, row_len);
        }
        src = copy;
        src_stride = row_len;
    }

    for (int y = 0; y < dst->h; y++) {
        const uint8_t *src_row = src ? src + (size_t)y * src_stride : NULL;
        uint8_t *dst_row = dst_data + (size_t)y * b->dst_stride;

        for (int x = 0; x < dst->w; x++) {
            uint8_t *d = dst_row + x * b->bypp;
            uint32_t src_pixel = 0, brush = 0, result;
            bool transparent = false;

            if (src && is_mono) {
                int bit = first_bit + x;
                bool set = src_row[bit / 8] >>
                           (b->lsb_first ? bit % 8 : 7 - bit % 8) & 1;

                src_pixel = set ? b->src_fg : b->src_bg;
                transparent = !set && b->src_transparent;
            } else if (src) {
                src_pixel = load_pixel(src_row + x * b->bypp, b->bypp);
                if (b->swap_source) {
                    src_pixel = b->bypp == 2 ? bswap16(src_pixel) :
                                               bswap32(src_pixel);
                }
            }
            if (uses_brush && !transparent) {
                brush = brush_pixel(b, dst->x + x, dst->y + y, &transparent);
            }
            if (!transparent &&
                blit_pixel(b, src_pixel, brush, load_pixel(d, b->bypp),
                           &result)) {
                store_pixel(d, b->bypp, result);
            }
        }
    }
}

static void copy_rows(uint8_t *dst, uint32_t dst_stride, const uint8_t *src,
                      uint32_t src_stride, size_t len, int rows)
{
    if (dst > src) {
        /* The end of the source may be the start of the destination */
        for (int y = rows - 1; y >= 0; y--) {
            memmove(dst + (size_t)y * dst_stride, src + (size_t)y * src_stride,
                    len);
        }
    } else {
        for (int y = 0; y < rows; y++) {
            memmove(dst + (size_t)y * dst_stride, src + (size_t)y * src_stride,
                    len);
        }
    }
}

static bool is_solid_fill(const ATIR100Blit *b, uint32_t *color)
{
    if (b->compare || b->write_mask != 0xffffffff) {
        return false;
    }
    switch (b->rop) {
    case 0x00:
        *color = 0;
        return true;
    case 0xff:
        *color = 0xffffffff;
        return true;
    case 0xf0:
        *color = b->brush_fg;
        return b->brush == 13 || b->brush == 14;
    default:
        return false;
    }
}

static bool areas_overlap(const ATIArea *a, const ATIArea *b)
{
    return a->addr < b->addr + b->len && b->addr < a->addr + a->len;
}

static void blit_run(ATIVGAState *s, const ATIR100Blit *b)
{
    unsigned int bits = b->bypp * 8;
    bool uses_source = rop_uses_source(b->rop) && b->source != SRC_NONE;
    bool from_memory = b->source == SRC_VRAM || b->source == SRC_MEMORY_MONO;
    unsigned int src_bits = b->source == SRC_MEMORY_MONO ||
                            b->source == SRC_HOST_MONO ? 1 : bits;
    ATIArea dst_area, src_area;
    const uint8_t *src = NULL;
    ATIRect dst, src_rect;
    uint32_t color;

    dst.x = MAX(b->dst.x, b->clip.x);
    dst.y = MAX(b->dst.y, b->clip.y);
    dst.w = MIN(b->dst.x + b->dst.w, b->clip.x + b->clip.w) - dst.x;
    dst.h = MIN(b->dst.y + b->dst.h, b->clip.y + b->clip.h) - dst.y;
    if (dst.w <= 0 || dst.h <= 0) {
        return;
    }
    trace_ati_r100_2d(b->rop, b->source, dst.x, dst.y, dst.w, dst.h,
                      b->dst_addr, b->dst_stride, bits);

    src_rect = (ATIRect) {
        b->src_x + dst.x - b->dst.x, b->src_y + dst.y - b->dst.y, dst.w, dst.h
    };
    if (uses_source && from_memory) {
        uint64_t len = (uint64_t)src_rect.h * b->src_stride;

        ati_3d_sync_range(s, b->src_addr + src_rect.y * b->src_stride, len,
                          false);
        if (!area_get(s, b->src_addr, b->src_stride, &src_rect, src_bits, true,
                      &src_area)) {
            qemu_log_mask(LOG_GUEST_ERROR, "ati: bad 2D source at 0x%x\n",
                          b->src_addr);
            return;
        }
        src = src_area.data;
    } else if (uses_source) {
        src = b->host_data + (size_t)src_rect.y * b->src_stride +
              (size_t)src_rect.x * src_bits / 8;
    }

    if (is_solid_fill(b, &color) &&
        ati_3d_fill(s, b->dst_addr, b->dst_stride, b->bypp, dst.x, dst.y,
                    dst.w, dst.h, color)) {
        return;
    }
    ati_3d_sync_range(s, b->dst_addr + dst.y * b->dst_stride,
                      (uint64_t)dst.h * b->dst_stride, true);
    if (!area_get(s, b->dst_addr, b->dst_stride, &dst, bits, true,
                  &dst_area)) {
        qemu_log_mask(LOG_GUEST_ERROR, "ati: bad 2D destination at 0x%x\n",
                      b->dst_addr);
    } else {
        if (is_solid_fill(b, &color)) {
            for (int x = 0; x < dst.w; x++) {
                store_pixel(dst_area.data + x * b->bypp, b->bypp, color);
            }
            for (int y = 1; y < dst.h; y++) {
                memcpy(dst_area.data + (size_t)y * b->dst_stride,
                       dst_area.data, dst.w * b->bypp);
            }
        } else if (src && b->rop == 0xcc && src_bits == bits &&
                   !b->swap_source && !b->compare &&
                   b->write_mask == 0xffffffff &&
                   (!from_memory || b->src_stride == b->dst_stride ||
                    !areas_overlap(&dst_area, &src_area))) {
            copy_rows(dst_area.data, b->dst_stride, src, b->src_stride,
                      dst.w * b->bypp, dst.h);
        } else {
            blit_slow(b, &dst, dst_area.data, src, b->src_stride,
                      src_rect.x * src_bits % 8);
        }
        area_put(s, &dst_area, true);
    }
    if (uses_source && from_memory) {
        area_put(s, &src_area, false);
    }
}

/*
 * HOST_DATA: the pixels of the rectangle. There is no padding between the rows
 * unless the guest wants them to start with a new byte.
 * Rows are drawn as soon as they are complete, some at a time.
 */
static uint64_t host_row_bits(const ATIR100Blit *b)
{
    uint64_t bits = (uint64_t)b->dst.w *
                    (b->source == SRC_HOST ? b->bypp * 8 : 1);

    return b->rows_aligned ? ROUND_UP(bits, 8) : bits;
}

static void host_data_draw(ATIVGAState *s)
{
    ATIR100HostData *hd = &s->r100->host_data;
    ATIR100Blit b = *hd->blit;
    uint64_t row_bits = host_row_bits(&b);
    uint32_t stride = DIV_ROUND_UP(row_bits, 8);
    uint32_t rows = MIN((hd->len * 8ULL - hd->skip_bits) / row_bits,
                        b.dst.h - hd->row);
    g_autofree uint8_t *aligned = NULL;
    uint64_t used;

    if (!rows) {
        return;
    }
    b.host_data = hd->buf;
    if (row_bits % 8) {
        /* Let every row start with a new byte */
        aligned = g_malloc0((size_t)rows * stride);
        for (uint32_t y = 0; y < rows; y++) {
            for (uint32_t x = 0; x < row_bits; x++) {
                uint64_t bit = hd->skip_bits + y * row_bits + x;
                bool set = hd->buf[bit / 8] >>
                           (b.lsb_first ? bit % 8 : 7 - bit % 8) & 1;

                aligned[y * stride + x / 8] |=
                    set << (b.lsb_first ? x % 8 : 7 - x % 8);
            }
        }
        b.host_data = aligned;
    }
    b.src_x = 0;
    b.src_y = 0;
    b.src_stride = stride;
    b.dst.y += hd->row;
    b.dst.h = rows;
    blit_run(s, &b);

    hd->row += rows;
    used = hd->skip_bits + rows * row_bits;
    hd->skip_bits = used % 8;
    hd->len -= used / 8;
    memmove(hd->buf, hd->buf + used / 8, hd->len);
}

void ati_r100_host_data_reset(ATIVGAState *s)
{
    ATIR100HostData *hd = &s->r100->host_data;

    hd->active = false;
    g_clear_pointer(&hd->blit, g_free);
}

static void host_data_start(ATIVGAState *s, const ATIR100Blit *b)
{
    ATIR100HostData *hd = &s->r100->host_data;
    uint64_t row_len = DIV_ROUND_UP(host_row_bits(b), 8);

    /* A row has up to 0x3fff pixels, so there is always room for one */
    QEMU_BUILD_BUG_ON(sizeof(hd->buf) < 0x3fff * 4 + 4);
    if (!b->dst.w || !b->dst.h) {
        return;
    }
    hd->active = true;
    hd->blit = g_memdup2(b, sizeof(*b));
    hd->len = 0;
    hd->skip_bits = 0;
    hd->row = 0;
    hd->bits_left = host_row_bits(b) * b->dst.h;
    hd->flush_len = MAX(row_len, MIN(row_len * 32, sizeof(hd->buf) / 2));
}

void ati_r100_host_data_write(ATIVGAState *s, uint32_t data, bool last)
{
    ATIR100HostData *hd = &s->r100->host_data;

    if (!hd->active) {
        return;
    }
    /*
     * The driver of Mac OS writes the pixels with the byte order of the VRAM.
     * Others can have the engine swap them.
     */
    if (!hd->blit->big_endian && hd->blit->source == SRC_HOST &&
        (s->regs.dp_datatype & DP_HOST_BIG_ENDIAN_EN)) {
        data = ati_swap32(data, hd->blit->bypp == 4 ? 2 :
                                hd->blit->bypp == 2 ? 1 : 0);
    }
    stl_le_p(hd->buf + hd->len, data);
    hd->len += 4;
    hd->bits_left -= MIN(hd->bits_left, 32);
    if (last || !hd->bits_left || hd->len >= hd->flush_len) {
        host_data_draw(s);
    }
    if (last || !hd->bits_left) {
        ati_r100_host_data_reset(s);
    }
}

void ati_r100_blt(ATIVGAState *s)
{
    ATIR100Blit b;

    ati_r100_host_data_reset(s);
    if (!blit_setup(s, &b)) {
        return;
    }
    if (b.source == SRC_HOST || b.source == SRC_HOST_MONO) {
        host_data_start(s, &b);
    } else {
        blit_run(s, &b);
    }
}

/*
 * The CNTL_* packets. What follows DP_GUI_MASTER_CNTL depends on its bits:
 * source and destination pitch and offset, source and destination clipping,
 * the brush. Everything is written to the registers it belongs to.
 */
static unsigned int packet_header(ATIVGAState *s, const uint32_t *d,
                                  unsigned int n)
{
    uint32_t gmc = d[0];
    unsigned int i = 1;
    unsigned int brush_dwords;

    ati_r100_reg_write(s, DP_GUI_MASTER_CNTL, gmc);
    if ((gmc & GMC_SRC_PITCH_OFFSET_CNTL) && i < n) {
        ati_r100_reg_write(s, SRC_PITCH_OFFSET, d[i++]);
    }
    if ((gmc & GMC_DST_PITCH_OFFSET_CNTL) && i < n) {
        ati_r100_reg_write(s, DST_PITCH_OFFSET, d[i++]);
    }
    if ((gmc & GMC_SRC_CLIPPING) && i < n) {
        ati_r100_reg_write(s, SRC_SC_BOTTOM_RIGHT, d[i++]);
    }
    if ((gmc & GMC_DST_CLIPPING) && i + 1 < n) {
        ati_r100_reg_write(s, SC_TOP_LEFT, d[i++]);
        ati_r100_reg_write(s, SC_BOTTOM_RIGHT, d[i++]);
    }

    switch ((gmc >> 4) & 15) {
    case BRUSH_MONO:
        if (i < n) {
            ati_r100_reg_write(s, DP_BRUSH_BKGD_CLR, d[i++]);
        }
        /* fall through */
    case BRUSH_MONO_TRANSPARENT:
        if (i < n) {
            ati_r100_reg_write(s, DP_BRUSH_FRGD_CLR, d[i++]);
        }
        brush_dwords = 2;
        break;
    case BRUSH_COLOR:
        brush_dwords = 16 * bytes_per_pixel(gmc >> 8);
        break;
    case BRUSH_COLOR_ROW:
    case BRUSH_COLOR_COLUMN:
        brush_dwords = 2 * bytes_per_pixel(gmc >> 8);
        break;
    case 13:
        if (i < n) {
            ati_r100_reg_write(s, DP_BRUSH_FRGD_CLR, d[i++]);
        }
        /* fall through */
    default:
        brush_dwords = 0;
        break;
    }
    for (unsigned int j = 0; j < brush_dwords && i < n; j++) {
        ati_r100_reg_write(s, BRUSH_DATA0 + j * 4, d[i++]);
    }
    if ((gmc & GMC_LD_BRUSH_Y_X) && i < n) {
        ati_r100_reg_write(s, BRUSH_Y_X, d[i++]);
    }
    return i;
}

bool ati_r100_2d_packet(ATIVGAState *s, uint8_t op, const uint32_t *d,
                        unsigned int n, unsigned int *pos)
{
    unsigned int i = *pos;
    unsigned int step;

    if (!i) {
        i = packet_header(s, d, n);
        if (op == 0x94) {       /* CNTL_HOSTDATA_BLT */
            unsigned int end;

            if (i + 5 > n) {
                return true;
            }
            ati_r100_reg_write(s, DP_SRC_FRGD_CLR, d[i]);
            ati_r100_reg_write(s, DP_SRC_BKGD_CLR, d[i + 1]);
            ati_r100_reg_write(s, DST_Y_X, d[i + 2]);
            ati_r100_reg_write(s, DST_HEIGHT_WIDTH, d[i + 3]);
            end = i + 5 + MIN(d[i + 4], n - i - 5);
            for (i += 5; i < end; i++) {
                ati_r100_host_data_write(s, d[i], i + 1 == end);
            }
            return true;
        }
        if (op == 0x9c && i + 2 < n) {
            /* The guest writes CLR_CMP_MASK itself */
            ati_r100_reg_write(s, CLR_CMP_CNTL, d[i++]);
            ati_r100_reg_write(s, CLR_CMP_CLR_SRC, d[i++]);
            ati_r100_reg_write(s, CLR_CMP_CLR_DST, d[i++]);
        }
    }

    switch (op) {
    case 0x91: /* CNTL_PAINT */
    case 0x9a: /* CNTL_PAINT_MULTI */
        step = 2;
        break;
    case 0x92: /* CNTL_BITBLT */
    case 0x9b: /* CNTL_BITBLT_MULTI */
    case 0x9c: /* CNTL_TRANS_BITBLT */
        step = 3;
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "ati: 2D packet 0x%02x\n", op);
        return true;
    }

    /* A packet can have thousands of rectangles */
    while (i + step <= n) {
        if (op == 0x91) {
            /* Two corners, and the size excludes the second one */
            int w = (d[i + 1] & 0xffff) - (d[i] & 0xffff);
            int h = (d[i + 1] >> 16) - (d[i] >> 16);

            if (w > 0 && h > 0) {
                ati_r100_reg_write(s, DST_Y_X, d[i]);
                ati_r100_reg_write(s, DST_HEIGHT_WIDTH, h << 16 | w);
            }
        } else {
            if (step == 3) {
                ati_r100_reg_write(s, SRC_X_Y, d[i]);
            }
            ati_r100_reg_write(s, DST_X_Y, d[i + step - 2]);
            ati_r100_reg_write(s, DST_WIDTH_HEIGHT, d[i + step - 1]);
        }
        i += step;
        *pos = i;
        if (ati_cp_out_of_time(s)) {
            return i + step > n;
        }
    }
    return true;
}
