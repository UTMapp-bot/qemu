/*
 * QEMU ATI Radeon R100 emulation: registers and display
 *
 * Copyright (c) 2026 RetroBoot contributors
 * Copyright (c) 2026 Bruno Castelló
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The parts of ati-vga which only the r100 model has. Registers that it has in
 * common with the other models are handled in ati.c.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "hw/nvram/fw_cfg.h"
#include "migration/blocker.h"
#include "system/system.h"
#include "ui/pixel_ops.h"
#include "ati_r100.h"
#include "ati_regs.h"
#include "trace.h"

/*
 * Byte order
 */

unsigned int ati_r100_cpu_swap(ATIVGAState *s, uint32_t offset)
{
    const uint32_t *regs = s->r100->regs;
    uint32_t surface = regs[SURFACE_CNTL / 4];
    unsigned int swap;

    if (!(surface & SURF_TRANSLATION_DIS)) {
        for (int i = 0; i < 8; i++) {
            const uint32_t *r = &regs[SURFACE0_LOWER_BOUND / 4 + i * 4];

            if (r[0] < r[1] && offset >= r[0] && offset <= r[1]) {
                swap = (r[2] >> SURF_AP1_SWP_SHIFT) & 3;
                return swap ? swap : (r[2] >> SURF_AP0_SWP_SHIFT) & 3;
            }
        }
    }

    /* The driver of Mac OS uses the second aperture, others the first one */
    swap = (surface >> SURF_AP1_SWP_SHIFT) & 3;
    return swap ? swap : (surface >> SURF_AP0_SWP_SHIFT) & 3;
}

/*
 * Display
 */

static uint32_t front_len(ATIVGAState *s)
{
    return s->vga.vbe_line_offset * s->vga.vbe_regs[VBE_DISPI_INDEX_YRES];
}

void ati_r100_front(ATIVGAState *s, uint64_t *offset, uint64_t *len)
{
    *offset = s->vga.vbe_start_addr * 4ULL;
    *len = s->r100->bpp ? front_len(s) : 0;
}

void ati_r100_next_front(ATIVGAState *s, uint64_t *offset, uint64_t *len)
{
    *offset = s->regs.crtc_offset & 0x07ffffff;
    *len = s->r100->bpp ? front_len(s) : 0;
}

/*
 * A page flip waits until the frame which it shows has been copied from the
 * renderer to VRAM.
 */
void ati_r100_finish_flip(ATIVGAState *s)
{
    uint64_t offset, len;

    if (!s->r100->flip_pending) {
        return;
    }
    ati_r100_next_front(s, &offset, &len);
    if (!ati_3d_pending(s, offset, len)) {
        s->r100->flip_pending = false;
        ati_vga_set_offset(s, offset);
    }
}

/* Everything that the format of the display depends on */
static uint64_t mode_signature(ATIVGAState *s)
{
    uint32_t values[] = {
        s->regs.crtc_gen_cntl & (CRTC2_EXT_DISP_EN | CRTC2_EN |
                                 CRTC_PIX_WIDTH_MASK),
        s->regs.crtc_h_total_disp >> 16,
        s->regs.crtc_v_total_disp >> 16,
        s->regs.crtc_pitch & 0x7ff,
        s->regs.dac_cntl & DAC_8BIT_EN,
        ati_r100_cpu_swap(s, s->regs.crtc_offset & 0x07ffffff),
    };
    uint64_t signature = 0;

    for (int i = 0; i < ARRAY_SIZE(values); i++) {
        signature = (signature ^ values[i]) * 0x100000001b3ULL;
    }
    return signature;
}

/* Guests set the registers of a mode in any order */
static void update_mode(ATIVGAState *s)
{
    ATIR100State *r100 = s->r100;
    uint64_t signature = mode_signature(s);
    const uint32_t enable = CRTC2_EXT_DISP_EN | CRTC2_EN;

    if (signature == r100->mode_signature) {
        return;
    }
    r100->mode_signature = signature;
    r100->flip_pending = false;
    ati_3d_forget_targets(s);
    ati_vga_switch_mode(s);
    r100->bpp = (s->regs.crtc_gen_cntl & enable) == enable ?
                s->vga.vbe_regs[VBE_DISPI_INDEX_BPP] : 0;
    if (r100->bpp <= 8) {
        r100->gamma_loaded = false;
    }
    trace_ati_r100_mode(s->vga.vbe_regs[VBE_DISPI_INDEX_XRES],
                        s->vga.vbe_regs[VBE_DISPI_INDEX_YRES], r100->bpp,
                        s->vga.vbe_line_offset, s->vga.big_endian_fb);
}

/*
 * In a mode without a palette its entries are the gamma ramp, which VGA does
 * not know. Mac OS uses it to fade the screen. It has no effect until the
 * guest has loaded one, or the default palette would change the colours.
 * Returns false if there is nothing to change.
 */
static bool get_gamma(ATIVGAState *s, uint8_t lut[3][256])
{
    const uint8_t *palette = s->vga.palette;
    bool identity = true;

    if (!s->r100->gamma_loaded || s->r100->bpp <= 8) {
        return false;
    }
    for (int i = 0; i < 256; i++) {
        /* 5 and 6 bit values use every eighth or fourth entry */
        for (int c = 0; c < 3; c++) {
            int bits = s->r100->bpp == 15 ? 5 :
                       s->r100->bpp == 16 ? (c == 1 ? 6 : 5) : 8;
            int entry = i & (0xff << (8 - bits));

            lut[c][i] = palette[entry * 3 + c];
            if (!s->vga.dac_8bit) {
                lut[c][i] = c6_to_8(lut[c][i]);
            }
            identity &= lut[c][i] == entry;
        }
    }
    return !identity;
}

static void apply_gamma(ATIVGAState *s, const uint8_t lut[3][256])
{
    DisplaySurface *surface = qemu_console_surface(s->vga.con);
    PixelFormat pf;

    if (!surface_is_allocated(surface) ||
        surface_bits_per_pixel(surface) != 32) {
        return;
    }
    pf = qemu_pixelformat_from_pixman(surface_format(surface));
    for (int y = 0; y < surface_height(surface); y++) {
        uint32_t *row = surface_data(surface) + y * surface_stride(surface);

        for (int x = 0; x < surface_width(surface); x++) {
            uint32_t r = lut[0][(row[x] >> pf.rshift) & 0xff];
            uint32_t g = lut[1][(row[x] >> pf.gshift) & 0xff];
            uint32_t b = lut[2][(row[x] >> pf.bshift) & 0xff];

            row[x] = r << pf.rshift | g << pf.gshift | b << pf.bshift;
        }
    }
    qemu_console_update_full(s->vga.con);
}

static void show_frames(ATIVGAState *s)
{
    MemReentrancyGuard *guard = &DEVICE(s)->mem_reentrancy_guard;
    bool engaged = guard->engaged_in_io;

    /* A frame can go to system memory. Don't let it get to the registers. */
    guard->engaged_in_io = true;
    ati_3d_land(s);
    guard->engaged_in_io = engaged;
    ati_r100_finish_flip(s);
    ati_3d_read_frames(s);
}

static bool r100_gfx_update(void *opaque)
{
    ATIVGAState *s = container_of(opaque, ATIVGAState, vga);
    ATIR100State *r100 = s->r100;
    uint8_t gamma[3][256];
    bool has_gamma, ret;

    if (!ati_3d_busy(s)) {
        /* Otherwise the vCPU waits for one of the frames, show the last one */
        show_frames(s);
    }
    ati_3d_before_display(s);
    has_gamma = get_gamma(s, gamma);
    /* The ramp and the cursor must not get into the VRAM */
    s->vga.force_shadow = has_gamma ||
                          (s->cursor_guest_mode &&
                           (s->regs.crtc_gen_cntl & CRTC2_CUR_EN));
    if (r100->gamma_applied || has_gamma) {
        /* The ramp has changed the surface. Draw all of it again. */
        r100->vga_ops->invalidate(&s->vga);
    }
    ret = r100->vga_ops->gfx_update(&s->vga);
    ati_3d_after_display(s);
    if (has_gamma) {
        apply_gamma(s, gamma);
    }
    r100->gamma_applied = has_gamma;
    return ret;
}

void ati_r100_vblank(ATIVGAState *s)
{
    if (!ati_3d_busy(s)) {
        show_frames(s);
    }
}

/*
 * Cursor
 */

/* CUR_MODE 2 and 3: ARGB, with 64 pixels in each row */
static bool cursor_is_argb(ATIVGAState *s)
{
    return extract32(s->regs.crtc_gen_cntl, 20, 3) / 2 == 1;
}

/*
 * CUR_OFFSET points to the first row that is visible, and CUR_HORZ_VERT_OFF is
 * the number of columns and rows that are cut off at the left and the top.
 */
static bool cursor_vram_offset(ATIVGAState *s, uint32_t *offset)
{
    uint32_t stride = cursor_is_argb(s) ? 256 : 16;
    uint32_t rows = s->regs.cur_hv_offs & 63;

    *offset = s->regs.cur_offset & 0x07fffff0;
    if (*offset < rows * stride) {
        return false;
    }
    *offset -= rows * stride;
    return *offset + 64 * stride <= s->vga.vram_size;
}

/* Pixel of the image, with straight alpha */
static uint32_t cursor_argb(ATIVGAState *s, uint32_t offset, unsigned int swap,
                            int x, int y)
{
    return ati_swap32(ldl_le_p(s->vga.vram_ptr + offset + y * 256 + x * 4),
                      swap);
}

void ati_r100_cursor_define(ATIVGAState *s)
{
    uint32_t offset;

    if ((s->regs.cur_offset & BIT(31)) || !cursor_vram_offset(s, &offset)) {
        return;
    }
    if (s->cursor_guest_mode) {
        /* The image can change at the same address */
        vga_invalidate_scanlines(&s->vga, s->vga.hw_cursor_y,
                                 s->vga.hw_cursor_y + 63);
        return;
    }
    if (!s->cursor) {
        s->cursor = cursor_alloc(64, 64);
    }
    if (cursor_is_argb(s)) {
        unsigned int swap = ati_r100_cpu_swap(s, offset);

        for (int i = 0; i < 64 * 64; i++) {
            uint32_t pixel = cursor_argb(s, offset, swap, i % 64, i / 64);
            uint32_t alpha = pixel >> 24;

            /* The displays want it multiplied by alpha */
            s->cursor->data[i] = alpha << 24 |
                (((pixel >> 16) & 0xff) * alpha + 127) / 255 << 16 |
                (((pixel >> 8) & 0xff) * alpha + 127) / 255 << 8 |
                ((pixel & 0xff) * alpha + 127) / 255;
        }
    } else {
        uint64_t and_mask[64], xor_mask[64];

        for (int i = 0; i < 64; i++) {
            const uint8_t *row = s->vga.vram_ptr + offset + i * 16;

            and_mask[i] = ldq_he_p(row);
            xor_mask[i] = ldq_he_p(row + 8);
        }
        cursor_set_mono(s->cursor, s->regs.cur_color1, s->regs.cur_color0,
                        (uint8_t *)xor_mask, 1, (uint8_t *)and_mask);
    }
    s->cursor->hot_x = extract32(s->regs.cur_hv_offs, 16, 6);
    s->cursor->hot_y = extract32(s->regs.cur_hv_offs, 0, 6);
    qemu_console_set_cursor(s->vga.con, s->cursor);
}

/* With guest_hwcursor=on the cursor is drawn into the picture */
static void r100_cursor_invalidate(VGACommonState *vga)
{
    ATIVGAState *s = container_of(vga, ATIVGAState, vga);
    int size = (s->regs.crtc_gen_cntl & CRTC2_CUR_EN) ? 64 : 0;

    if (s->regs.cur_offset & BIT(31)) {
        return;
    }
    if (s->cursor_size != size ||
        vga->hw_cursor_x != s->regs.cur_hv_pos >> 16 ||
        vga->hw_cursor_y != (s->regs.cur_hv_pos & 0xffff) ||
        s->cursor_offset != s->regs.cur_offset) {
        vga_invalidate_scanlines(vga, vga->hw_cursor_y, vga->hw_cursor_y + 63);
        vga->hw_cursor_x = s->regs.cur_hv_pos >> 16;
        vga->hw_cursor_y = s->regs.cur_hv_pos & 0xffff;
        s->cursor_offset = s->regs.cur_offset;
        s->cursor_size = size;
        if (size) {
            vga_invalidate_scanlines(vga, vga->hw_cursor_y,
                                     vga->hw_cursor_y + 63);
        }
    }
}

static void r100_cursor_draw_line(VGACommonState *vga, uint8_t *d, int scr_y)
{
    ATIVGAState *s = container_of(vga, ATIVGAState, vga);
    int width = surface_width(qemu_console_surface(vga->con));
    int left = extract32(s->regs.cur_hv_offs, 16, 6);
    int y = scr_y - (int)vga->hw_cursor_y +
            extract32(s->regs.cur_hv_offs, 0, 6);
    uint32_t *line = (uint32_t *)d;
    uint64_t and_mask = 0, xor_mask = 0;
    unsigned int swap = 0;
    uint32_t offset;

    if (!(s->regs.crtc_gen_cntl & CRTC2_CUR_EN) ||
        scr_y < vga->hw_cursor_y || y >= 64 ||
        !cursor_vram_offset(s, &offset)) {
        return;
    }
    if (cursor_is_argb(s)) {
        swap = ati_r100_cpu_swap(s, offset);
    } else {
        and_mask = ldq_be_p(vga->vram_ptr + offset + y * 16);
        xor_mask = ldq_be_p(vga->vram_ptr + offset + y * 16 + 8);
    }
    for (int x = left; x < 64; x++) {
        int scr_x = vga->hw_cursor_x + x - left;
        uint32_t *pixel = &line[scr_x];

        if (scr_x >= width) {
            break;
        }
        if (cursor_is_argb(s)) {
            uint32_t src = cursor_argb(s, offset, swap, x, y);
            uint32_t alpha = src >> 24;
            uint32_t dst = 0;

            for (int shift = 0; shift < 24; shift += 8) {
                dst |= (((src >> shift) & 0xff) * alpha +
                        ((*pixel >> shift) & 0xff) * (255 - alpha) + 127) /
                       255 << shift;
            }
            *pixel = 0xff000000 | dst;
        } else if (!(and_mask >> (63 - x) & 1)) {
            *pixel = 0xff000000 | (xor_mask >> (63 - x) & 1 ?
                                   s->regs.cur_color1 : s->regs.cur_color0);
        } else if (xor_mask >> (63 - x) & 1) {
            *pixel ^= 0xffffffff;
        }
    }
}

/*
 * Monitor
 */

/*
 * Detailed timing for 60 Hz with the reduced blanking of VESA CVT 1.1: 160
 * pixels of horizontal blank (48 front porch, 32 sync), 3 lines of front porch
 * and at least 460 us of vertical blank, and a clock in steps of 0.25 MHz.
 */
typedef struct ATITiming {
    unsigned int clock;         /* 10 kHz */
    unsigned int width, height;
    unsigned int hblank, hfront, hsync;
    unsigned int vblank, vfront, vsync;
} ATITiming;

static ATITiming cvt_timing(unsigned int width, unsigned int height)
{
    ATITiming t = {
        .width = width,
        .height = height,
        .hblank = 160,
        .hfront = 48,
        .hsync = 32,
        .vfront = 3,
    };
    /* Of a frame of 16666.67 us, 16206.67 us are left for the lines */
    unsigned int vblank = 460ULL * height * 3 / 48620 + 1;

    if (width * 3 == height * 4) {
        t.vsync = 4;
    } else if (width * 9 == height * 16) {
        t.vsync = 5;
    } else if (width * 10 == height * 16) {
        t.vsync = 6;
    } else if (width * 4 == height * 5) {
        t.vsync = 7;
    } else {
        t.vsync = 10;
    }
    t.vblank = MAX(vblank, t.vfront + t.vsync + 6);
    t.clock = 60ULL * (height + t.vblank) * (width + t.hblank) / 250000 * 25;
    return t;
}

static void edid_detailed_timing(uint8_t *d, unsigned int width,
                                 unsigned int height)
{
    ATITiming t = cvt_timing(width, height);

    memset(d, 0, 18);
    stw_le_p(d, t.clock);
    d[2] = t.width;
    d[3] = t.hblank;
    d[4] = t.width >> 8 << 4 | t.hblank >> 8;
    d[5] = t.height;
    d[6] = t.vblank;
    d[7] = t.height >> 8 << 4 | t.vblank >> 8;
    d[8] = t.hfront;
    d[9] = t.hsync;
    d[10] = t.vfront << 4 | t.vsync;
    d[17] = 0x1a; /* separate sync, positive for hsync, negative for vsync */
}

/*
 * The monitor is a CRT at the VGA port. The driver of Mac OS programs a flat
 * panel if it finds a digital one at the DVI port, which is not emulated.
 *
 * That driver only takes a detailed timing which it would have calculated
 * itself, and it can mix up the sizes if there is more than one: then it takes
 * the end of the screen for free memory. So the timing for the preferred mode
 * has to be the only one.
 *
 * Mac OS starts with the mode that has about 72 pixels per inch.
 */
static void set_edid(ATIVGAState *s)
{
    qemu_edid_info *info = &s->i2cddc.edid_info;
    uint8_t *edid = s->i2cddc.edid_blob;
    uint8_t sum = 0;

    /* The mode of the firmware, graphic_width is 0 where it does not set one */
    if (!info->prefx) {
        info->prefx = graphic_width ? graphic_width : 1280;
    }
    if (!info->prefy) {
        info->prefy = graphic_height ? graphic_height : 800;
    }
    info->prefx = ROUND_DOWN(info->prefx, 8);   /* the CRTC cannot do others */
    info->width_mm = qemu_edid_dpi_to_mm(72, info->prefx);
    info->height_mm = qemu_edid_dpi_to_mm(72, info->prefy);
    qemu_edid_generate(edid, sizeof(s->i2cddc.edid_blob), info);

    edid[20] = 0x0e;            /* analog, 0.7 V, separate and composite sync */
    edid[24] = (edid[24] & ~0x18) | 0x08;       /* colour display */
    if (info->prefx < 4096 && info->prefy < 4096) {
        edid_detailed_timing(edid + 54, info->prefx, info->prefy);
    }

    for (int i = 0; i < 127; i++) {
        sum += edid[i];
    }
    edid[127] = -sum;
}

/*
 * The firmware gives this to the driver of Mac OS, as the ATYA property of the
 * device tree. It is the mode that the driver starts with: the one of the
 * firmware here. Without the property it takes a different one, and the size
 * of the screen changes twice during the start.
 */
static void add_boot_mode(ATIVGAState *s)
{
    FWCfgState *fw_cfg = fw_cfg_find();
    ATITiming t = cvt_timing(ROUND_DOWN(graphic_width, 8), graphic_height);
    unsigned int htotal = t.width + t.hblank;
    unsigned int vtotal = t.height + t.vblank;
    const char *name = "etc/ati/ATYA";
    uint8_t *data;

    if (!fw_cfg || !graphic_width || !graphic_height ||
        t.width >= 4096 || t.height >= 4096 ||
        t.width != s->i2cddc.edid_info.prefx ||
        t.height != s->i2cddc.edid_info.prefy ||
        object_resolve_path_type("", TYPE_ATI_VGA, NULL) != OBJECT(s)) {
        /*
         * Not needed, or the driver has a different mode as the first one of
         * the detailed timings, or there is one for another card already
         */
        return;
    }
    data = g_malloc0(32);
    stw_be_p(data, 0x73);       /* first one of the detailed timings */
    stw_be_p(data + 4, graphic_depth == 8 ? 128 :
                       graphic_depth <= 16 ? 129 : 130);
    data[7] = s->i2cddc.edid_blob[127];
    stw_be_p(data + 8, t.clock);
    stw_be_p(data + 10, t.width);
    stw_be_p(data + 12, htotal);
    stw_be_p(data + 14, t.hfront);
    stw_be_p(data + 16, t.hsync);
    stw_be_p(data + 18, t.height);
    stw_be_p(data + 20, vtotal);
    stw_be_p(data + 22, t.vfront);
    stw_be_p(data + 24, t.vsync);
    data[30] = (t.clock * 10000ULL + htotal * vtotal / 2) / (htotal * vtotal);
    data[31] = 1;               /* positive hsync */
    fw_cfg_add_file(fw_cfg, name, data, 32);
}

/*
 * Registers
 */

/* These have handlers that take any size */
static bool reg_takes_bytes(uint32_t addr)
{
    switch (addr & ~3) {
    case MM_DATA:
    case CLOCK_CNTL_INDEX:
    case CLOCK_CNTL_DATA:
    case BIOS_0_SCRATCH ... BUS_CNTL - 4:
    case CRTC_GEN_CNTL:
    case CRTC_EXT_CNTL:
    case GPIO_VGA_DDC:
    case GPIO_DVI_DDC:
    case GPIO_MONID:
    case PALETTE_INDEX:
    case PALETTE_DATA:
    case CUR_OFFSET:
    case CUR_HORZ_VERT_POSN:
    case CUR_HORZ_VERT_OFF:
    case CUR_CLR0:
    case CUR_CLR1:
        return true;
    default:
        return false;
    }
}

/* The monitor is at the VGA port, nothing pulls the lines of the other low */
static void ddc_write(ATIVGAState *s, uint32_t addr, uint32_t data,
                      unsigned int size)
{
    bool is_vga = (addr & ~3) == GPIO_VGA_DDC;
    uint32_t *reg = is_vga ? &s->regs.gpio_vga_ddc : &s->regs.gpio_dvi_ddc;
    unsigned int byte = addr & 3;

    *reg = deposit32(*reg, byte * 8, size * 8, data);
    if (!is_vga) {
        *reg |= 0x300;
        *reg &= ~((*reg >> 16 & ~*reg & 3) << 8);
    } else if ((byte <= 2 && byte + size > 2) ||
               (byte == 0 && (*reg & 0x30000))) {
        *reg = ati_i2c(&s->bbi2c, *reg, 0);
    }
}

static void after_reg_write(ATIVGAState *s, uint32_t addr)
{
    ATIR100State *r100 = s->r100;

    switch (addr & ~3) {
    case CRTC_GEN_CNTL:
    case CRTC_EXT_CNTL:
    case CRTC_H_TOTAL_DISP:
    case CRTC_V_TOTAL_DISP:
    case CRTC_PITCH:
    case DAC_CNTL:
    case SURFACE_CNTL:
    case SURFACE0_LOWER_BOUND ... SURFACE0_INFO + 7 * 16:
        update_mode(s);
        break;
    case PALETTE_DATA:
    case PALETTE_30_DATA:
        r100->gamma_loaded = r100->bpp > 8;
        break;
    case SRC_OFFSET:
        r100->src_offset = s->regs.src_offset;
        break;
    case SRC_PITCH_OFFSET:
        r100->src_offset = s->regs.src_offset;
        /* fall through */
    case SRC_PITCH:
        r100->src_pitch = s->regs.src_pitch;
        r100->src_tile = s->regs.src_tile;
        break;
    case DST_OFFSET:
        r100->dst_offset = s->regs.dst_offset;
        break;
    case DST_PITCH_OFFSET:
        r100->dst_offset = s->regs.dst_offset;
        /* fall through */
    case DST_PITCH:
        r100->dst_pitch = s->regs.dst_pitch;
        r100->dst_tile = s->regs.dst_tile;
        break;
    case DP_GUI_MASTER_CNTL:
        /* This register has no field for it */
        s->regs.dp_datatype |= r100->regs[DP_DATATYPE / 4] &
                               DP_HOST_BIG_ENDIAN_EN;
        /* The other models would keep the default values */
        if (s->regs.dp_gui_master_cntl & GMC_SRC_PITCH_OFFSET_CNTL) {
            s->regs.src_offset = r100->src_offset;
            s->regs.src_pitch = r100->src_pitch;
            s->regs.src_tile = r100->src_tile;
        }
        if (s->regs.dp_gui_master_cntl & GMC_DST_PITCH_OFFSET_CNTL) {
            s->regs.dst_offset = r100->dst_offset;
            s->regs.dst_pitch = r100->dst_pitch;
            s->regs.dst_tile = r100->dst_tile;
        }
        break;
    }
}

static void reg_write(ATIVGAState *s, uint32_t addr, uint32_t data,
                      unsigned int size)
{
    ATIR100State *r100 = s->r100;
    uint32_t *reg = &r100->regs[addr / 4];
    uint32_t value = deposit32(*reg, (addr & 3) * 8, size * 8, data);

    if (addr >= CLOCK_CNTL_INDEX) {
        *reg = value;
    }
    if (size == 4 && ati_cp_reg_write(s, addr, data)) {
        return;
    }

    switch (addr) {
    case MM_DATA ... MM_DATA + 3:
        if (!(s->regs.mm_index & BIT(31))) {
            uint32_t index = s->regs.mm_index + addr - MM_DATA;

            if (index > MM_DATA + 3 && index + size <= ATI_REGS_SIZE) {
                reg_write(s, index, data, size);
            }
            return;
        }
        break;
    case CLOCK_CNTL_DATA ... CLOCK_CNTL_DATA + 3:
    {
        uint32_t index = r100->regs[CLOCK_CNTL_INDEX / 4];

        if (index & PLL_WR_EN) {
            uint32_t *pll = &r100->pll[index & 0x3f];

            *pll = deposit32(*pll, (addr & 3) * 8, size * 8, data);
        }
        return;
    }
    case GEN_INT_STATUS:
        if (data & SW_INT_FIRE) {
            /* The guest expects the results of what came before */
            ati_3d_sync(s);
            s->regs.gen_int_status |= SW_INT_TEST;
            ati_vga_update_irq(s);
            return;
        }
        s->regs.gen_int_status &= ~(data & SW_INT_TEST);
        break;
    case GEN_RESET_CNTL:
        if ((data & SOFT_RESET_GUI) && !r100->cp.running) {
            ati_cp_reset(s);
            ati_r100_host_data_reset(s);
        }
        return;
    case GPIO_VGA_DDC ... GPIO_DVI_DDC + 3:
        ddc_write(s, addr, data, size);
        return;
    case CRTC_OFFSET:
        if (!r100->bpp) {
            break;
        }
        /* Show the frame before this one, not to get ahead of the renderer */
        ati_3d_wait_frames(s);
        ati_r100_finish_flip(s);
        s->regs.crtc_offset = data & 0x87fffff8;
        ati_3d_read_frames(s);
        r100->flip_pending = true;
        ati_r100_finish_flip(s);
        trace_ati_r100_flip(data, r100->flip_pending);
        return;
    case HOST_DATA0 ... HOST_DATA_LAST:
        ati_r100_host_data_write(s, data, addr == HOST_DATA_LAST);
        return;
    case 0x1c00 ... 0x22fc:
        ati_3d_reg_write(s, addr, data);
        return;
    }

    ati_mm_write(s, addr, data, size);
    after_reg_write(s, addr);
}

/* A register write by the command processor */
void ati_r100_reg_write(ATIVGAState *s, uint32_t addr, uint32_t data)
{
    if (addr < ATI_REGS_SIZE) {
        reg_write(s, addr, data, 4);
    }
}

/* Registers that ati.c has a value for */
static bool is_common_reg(uint32_t addr)
{
    switch (addr) {
    case MM_INDEX:
    case BIOS_0_SCRATCH ... BUS_CNTL - 1:
    case GEN_INT_CNTL ... GEN_INT_STATUS:
    case CRTC_GEN_CNTL ... DAC_CNTL:
    case GPIO_VGA_DDC ... GPIO_MONID + 3:
    case PALETTE_INDEX ... PALETTE_30_DATA:
    case CNFG_CNTL:
    case CNFG_MEMSIZE ... CONFIG_REG_APER_SIZE:
    case HOST_PATH_CNTL:
    case MEM_SDRAM_MODE_REG:
    case CRTC_H_TOTAL_DISP ... CRTC_V_SYNC_STRT_WID:
    case CRTC_OFFSET ... CRTC_PITCH:
    case CUR_OFFSET ... CUR_CLR1 + 3:
    case 0xf00 ... 0xfff:
    case DST_OFFSET ... DST_Y:
    case DP_GUI_MASTER_CNTL:
    case DP_BRUSH_BKGD_CLR ... DP_BRUSH_FRGD_CLR:
    case SRC_OFFSET ... SRC_PITCH:
    case DP_SRC_FRGD_CLR ... DP_SRC_BKGD_CLR:
    case SC_LEFT ... SC_BOTTOM:
    case SRC_SC_RIGHT:
    case SRC_SC_BOTTOM:
    case DP_CNTL ... DP_WRITE_MASK:
    case DEFAULT_OFFSET ... DEFAULT_SC_BOTTOM_RIGHT:
        return true;
    default:
        return false;
    }
}

static uint32_t reg_read(ATIVGAState *s, uint32_t addr, unsigned int size)
{
    ATIR100State *r100 = s->r100;
    uint32_t value;

    if (size == 4 && ati_cp_reg_read(s, addr, &value)) {
        return value;
    }

    switch (addr) {
    case MM_DATA ... MM_DATA + 3:
        if (!(s->regs.mm_index & BIT(31))) {
            uint32_t index = s->regs.mm_index + addr - MM_DATA;

            if (index > MM_DATA + 3 && index + size <= ATI_REGS_SIZE) {
                return reg_read(s, index, size);
            }
            return 0;
        }
        return ati_mm_read(s, addr, size);
    case CLOCK_CNTL_DATA ... CLOCK_CNTL_DATA + 3:
    {
        uint32_t index = r100->regs[CLOCK_CNTL_INDEX / 4] & 0x3f;

        value = r100->pll[index];
        if (index == PPLL_REF_DIV) {
            value &= ~PPLL_ATOMIC_UPDATE_R;     /* takes effect at once */
        }
        return extract32(value, (addr & 3) * 8, size * 8);
    }
    case CONFIG_APER_1_BASE:
        return ati_mm_read(s, addr, size) +
               memory_region_size(&s->linear_aper) / 2;
    case MC_STATUS:
        return 7;               /* memory is powered up and idle */
    case RBBM_STATUS:
    case GUI_STAT:
        /* The guest waits for the engines */
        if (!ati_cp_run(s)) {
            return GUI_ACTIVE | 64;
        }
        ati_3d_sync(s);
        return 64;              /* free entries of the command FIFO */
    case WAIT_UNTIL:
        /*
         * The drivers of Mac OS 9 look here if the engines are idle and their
         * caches written back, and wait for up to 100 ms if they are not. What
         * was written to these bits does not matter.
         */
        value = r100->regs[addr / 4] & ~(WAIT_2D_IDLECLEAN | WAIT_3D_IDLECLEAN);
        if (ati_cp_run(s)) {
            ati_3d_sync(s);
            value |= WAIT_2D_IDLECLEAN | WAIT_3D_IDLECLEAN;
        }
        return value;
    default:
        if (is_common_reg(addr)) {
            return ati_mm_read(s, addr, size);
        }
        return extract32(r100->regs[addr / 4], (addr & 3) * 8, size * 8);
    }
}

/*
 * The driver of Mac OS uses the command queue and the HOST_DATA registers at
 * 0x2000 above their address.
 */
static uint32_t reg_alias(uint32_t addr)
{
    if ((addr >= 0x3000 && addr < 0x3200) ||
        (addr >= 0x37c0 && addr < 0x37e4)) {
        return addr - 0x2000;
    }
    return addr;
}

static uint64_t r100_mm_read(void *opaque, hwaddr addr, unsigned int size)
{
    ATIVGAState *s = opaque;

    addr = reg_alias(addr);
    if (size < 4 && !reg_takes_bytes(addr)) {
        return extract32(reg_read(s, addr & ~3, 4), (addr & 3) * 8, size * 8);
    }
    return reg_read(s, addr, size);
}

static void r100_mm_write(void *opaque, hwaddr addr, uint64_t data,
                          unsigned int size)
{
    ATIVGAState *s = opaque;

    addr = reg_alias(addr);
    if (size < 4 && !reg_takes_bytes(addr)) {
        /* Ones clear bits in GEN_INT_STATUS */
        uint32_t value = (addr & ~3) == GEN_INT_STATUS ? 0 :
                         s->r100->regs[addr / 4];

        data = deposit32(value, (addr & 3) * 8, size * 8, data);
        addr &= ~3;
        size = 4;
    }
    reg_write(s, addr, data, size);
}

static const MemoryRegionOps r100_mm_ops = {
    .read = r100_mm_read,
    .write = r100_mm_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

/*
 * Device
 */

void ati_r100_reset(ATIVGAState *s)
{
    ATIR100State *r100 = s->r100;

    ati_cp_reset(s);
    ati_r100_host_data_reset(s);
    ati_3d_reset(s);
    memset(&s->regs, 0, sizeof(s->regs));
    memset(r100->regs, 0, sizeof(r100->regs));
    memset(r100->pll, 0, sizeof(r100->pll));
    r100->src_offset = r100->src_pitch = r100->src_tile = 0;
    r100->dst_offset = r100->dst_pitch = r100->dst_tile = 0;
    r100->mode_signature = 0;
    r100->bpp = 0;
    r100->gamma_loaded = false;
    r100->flip_pending = false;
    /*
     * The clocks that the firmware of the card sets: 184.5 MHz for the engine
     * and the memory, from a reference clock of 27 MHz. Linux calculates with
     * them, and divides by them.
     */
    r100->pll[X_MPLL_REF_FB_DIV] = 41 << 16 | 41 << 8 | 12;
    r100->pll[RADEON_SCLK_CNTL] = 1;
    r100->pll[RADEON_MCLK_CNTL] = 1;
    s->regs.dp_write_mask = 0xffffffff;
    /*
     * The driver of Mac OS draws bitmaps with the 3D engine and has it use this
     * mask, but never sets it
     */
    r100->regs[RB3D_PLANEMASK / 4] = 0xffffffff;
}

bool ati_r100_realize(ATIVGAState *s, Error **errp)
{
    ATIR100State *r100;
    uint64_t aper_size = MAX(2 * (uint64_t)s->vga.vram_size, 16 * MiB);

    r100 = g_new0(ATIR100State, 1);
    error_setg(&r100->migration_blocker,
               "ati-vga model r100 does not support migration");
    if (migrate_add_blocker(&r100->migration_blocker, errp) < 0) {
        g_free(r100);
        return false;
    }
    s->r100 = r100;

    r100->vga_ops = s->vga.hw_ops;
    r100->hw_ops = *s->vga.hw_ops;
    r100->hw_ops.gfx_update = r100_gfx_update;
    qemu_graphic_console_set_hwops(s->vga.con, &r100->hw_ops, &s->vga);
    if (s->cursor_guest_mode) {
        s->vga.cursor_invalidate = r100_cursor_invalidate;
        s->vga.cursor_draw_line = r100_cursor_draw_line;
    }

    memory_region_init_io(&s->mm, OBJECT(s), &r100_mm_ops, s, "ati.mmregs",
                          ATI_REGS_SIZE);

    /*
     * The two apertures show the same VRAM. Keep the size low, mac99 has only
     * 256 MB of PCI memory.
     */
    if (s->linear_aper_sz < aper_size) {
        s->linear_aper_sz = aper_size;
    }
    memory_region_init_alias(&r100->aper1, OBJECT(s), "ati-linear-aperture1",
                             &s->vga.vram, 0, s->vga.vram_size);

    set_edid(s);
    add_boot_mode(s);
    ati_cp_init(s);
    ati_3d_init(s);
    return true;
}

void ati_r100_exit(ATIVGAState *s)
{
    ati_3d_exit(s);
    ati_cp_exit(s);
    ati_r100_host_data_reset(s);
    migrate_del_blocker(&s->r100->migration_blocker);
    g_free(s->r100);
    s->r100 = NULL;
}
