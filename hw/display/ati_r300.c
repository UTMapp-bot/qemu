/*
 * ATI Radeon 9700 PRO (R300)
 *
 * The graphics card that Mac OS X 10.4 and 10.5 know best among those with
 * programmable fragment shaders: Apple's own driver for it runs the desktop
 * (Quartz Extreme), Core Image and OpenGL. Linux and Windows drive it too.
 *
 * On a Mac the card's firmware would create its node in the device tree and
 * provide a display driver for the time before the accelerated one. ATI's
 * firmware cannot be shipped. OpenBIOS and QEMU's own display driver do that
 * job for QEMU's VGA, so this card answers to their few registers as well:
 * see ati_r300_ndrv_read().
 *
 * Not modelled: the second display controller, video overlay, capture and
 * decoding, TV output, multisampling (a pixel has one sample), tiling (tiled
 * surfaces are linear for everyone, see r300_tex.c), and the clocks, which
 * are plain registers.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/bitmap.h"
#include "qemu/bswap.h"
#include "qemu/datadir.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qemu/module.h"
#include "qemu/target-info.h"
#include "qemu/units.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/display/bochs-vbe.h"
#include "hw/nvram/fw_cfg.h"
#include "migration/vmstate.h"
#include "system/runstate.h"
#include "system/system.h"
#include "ui/surface.h"
/* with modules, the display is not linked to the devices */
#if defined(CONFIG_EGL) && !defined(CONFIG_MODULES)
#include "ui/egl-helpers.h"
#else
#define qemu_egl_angle_native_device ((void *)NULL)
#endif
#include "ati_r300.h"
#include "trace.h"

#define PCI_VENDOR_ID_ATI           0x1002
#define PCI_DEVICE_ID_ATI_R300_ND   0x4e44

#define VBLANK_PERIOD_NS    (NANOSECONDS_PER_SECOND / 60)

/* what Apple's driver puts behind the memory it is told about */
#define HIDDEN_VRAM         (4 * MiB)

/* ---- locking ---- */

void ati_r300_lock(ATIR300State *s)
{
    qatomic_inc(&s->waiters);
    qemu_mutex_lock(&s->lock);
    qatomic_dec(&s->waiters);
}

void ati_r300_unlock(ATIR300State *s)
{
    qemu_mutex_unlock(&s->lock);
}

/* ---- video memory ---- */

void ati_r300_vram_written(ATIR300State *s, uint32_t off, uint32_t len)
{
    uint32_t gen, first, last;

    if (!len || off >= s->vram_size) {
        return;
    }
    len = MIN(len, s->vram_size - off);
    first = off >> ATI_R300_PAGE_BITS;
    last = (off + len - 1) >> ATI_R300_PAGE_BITS;
    gen = qatomic_add_fetch(&s->gen, 1);
    for (uint32_t p = first; p <= last; p++) {
        qatomic_set(&s->page_gen[p], gen);
        set_bit_atomic(p, s->disp_dirty);
    }
    memory_region_set_dirty(&s->vram, off, len);
}

void ati_r300_harvest(ATIR300State *s)
{
    g_autofree DirtyBitmapSnapshot *snap =
        memory_region_snapshot_and_clear_dirty(&s->vram, 0, s->vram_size,
                                               DIRTY_MEMORY_VGA);
    uint32_t gen = qatomic_add_fetch(&s->gen, 1);
    const uint32_t block = 64 * ATI_R300_PAGE_SIZE;

    for (uint32_t off = 0; off < s->vram_size; off += block) {
        if (!memory_region_snapshot_get_dirty(&s->vram, snap, off, block)) {
            continue;
        }
        for (uint32_t o = off; o < off + block; o += ATI_R300_PAGE_SIZE) {
            if (memory_region_snapshot_get_dirty(&s->vram, snap, o,
                                                 ATI_R300_PAGE_SIZE)) {
                qatomic_set(&s->page_gen[o >> ATI_R300_PAGE_BITS], gen);
                set_bit_atomic(o >> ATI_R300_PAGE_BITS, s->disp_dirty);
            }
        }
    }
}

/* ---- apertures ---- */

/* Which byte lane a byte goes to: address bits to invert. */
static unsigned swap_lanes(uint32_t info, unsigned aper)
{
    unsigned mode = info >> (aper ? SURF_AP1_SWP_SHIFT : SURF_AP0_SWP_SHIFT);

    return mode & 2 ? 3 : mode & 1;
}

static bool surface_range(ATIR300State *s, unsigned n, uint32_t *lo,
                          uint32_t *hi)
{
    *lo = r300_reg(&s->r3, R_SURFACE0_LOWER_BOUND + n * SURFACE_STRIDE);
    *hi = r300_reg(&s->r3, R_SURFACE0_UPPER_BOUND + n * SURFACE_STRIDE);
    return *hi > *lo;
}

static unsigned aperture_lanes(ATIR300State *s, unsigned aper, uint32_t off)
{
    if (s->surfaces_live) {
        for (unsigned n = 0; n < NUM_SURFACES; n++) {
            uint32_t lo, hi;

            if (surface_range(s, n, &lo, &hi) && off >= lo && off <= hi) {
                return swap_lanes(r300_reg(&s->r3, R_SURFACE0_INFO +
                                           n * SURFACE_STRIDE), aper);
            }
        }
    }
    return swap_lanes(r300_reg(&s->r3, R_SURFACE_CNTL), aper);
}

static uint64_t swap_read(ATIR300State *s, unsigned aper, hwaddr addr,
                          unsigned size)
{
    unsigned x = aperture_lanes(s, aper, addr);
    uint32_t off = addr + (aper ? s->aper1_base : 0);
    uint64_t v = 0;

    if (size == 4 && x == 3 && !(off & 3)) {
        return ldl_le_p(s->vram_ptr + off);
    }
    for (unsigned i = 0; i < size; i++) {
        if (!((off + i) & 3)) {
            x = aperture_lanes(s, aper, addr + i);  /* the next dword */
        }
        v = v << 8 | s->vram_ptr[(off + i) ^ x];
    }
    return v;
}

static void swap_write(ATIR300State *s, unsigned aper, hwaddr addr,
                       uint64_t val, unsigned size)
{
    unsigned x = aperture_lanes(s, aper, addr);
    uint32_t off = addr + (aper ? s->aper1_base : 0);

    if (size == 4 && x == 3 && !(off & 3)) {
        stl_le_p(s->vram_ptr + off, val);
    } else {
        for (unsigned i = 0; i < size; i++) {
            if (!((off + i) & 3)) {
                x = aperture_lanes(s, aper, addr + i);
            }
            s->vram_ptr[(off + i) ^ x] = val >> (8 * (size - 1 - i));
        }
    }
    ati_r300_vram_written(s, off & ~3u,
                          ROUND_UP(off + size, 4) - (off & ~3u));
}

static uint64_t swap0_read(void *opaque, hwaddr addr, unsigned size)
{
    return swap_read(opaque, 0, addr, size);
}

static void swap0_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    swap_write(opaque, 0, addr, val, size);
}

static uint64_t swap1_read(void *opaque, hwaddr addr, unsigned size)
{
    return swap_read(opaque, 1, addr, size);
}

static void swap1_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    swap_write(opaque, 1, addr, val, size);
}

/* Big endian, so that the first byte in memory is the most significant. */
static const MemoryRegionOps swap_ops[2] = {
    {
        .read = swap0_read,
        .write = swap0_write,
        .endianness = DEVICE_BIG_ENDIAN,
        .valid = {
            .min_access_size = 1, .max_access_size = 8, .unaligned = true,
        },
        .impl = {
            .min_access_size = 1, .max_access_size = 8, .unaligned = true,
        },
    }, {
        .read = swap1_read,
        .write = swap1_write,
        .endianness = DEVICE_BIG_ENDIAN,
        .valid = {
            .min_access_size = 1, .max_access_size = 8, .unaligned = true,
        },
        .impl = {
            .min_access_size = 1, .max_access_size = 8, .unaligned = true,
        },
    },
};

/* Follow SURFACE_CNTL, the surfaces and HOST_PATH_CNTL. BQL and lock held. */
static void update_apertures(ATIR300State *s)
{
    bool swap[2], was_direct = s->direct;
    uint32_t cntl = r300_reg(&s->r3, R_SURFACE_CNTL);

    s->surfaces_live = false;
    for (int a = 0; a < 2; a++) {
        swap[a] = swap_lanes(cntl, a);
        for (unsigned n = 0; n < NUM_SURFACES; n++) {
            uint32_t lo, hi;

            if (surface_range(s, n, &lo, &hi)) {
                s->surfaces_live = true;
                swap[a] |= swap_lanes(r300_reg(&s->r3, R_SURFACE0_INFO +
                                               n * SURFACE_STRIDE), a);
            }
        }
    }
    s->aper1_base = r300_reg(&s->r3, R_HOST_PATH_CNTL) & HDP_APER_CNTL ?
                    s->aper_size : 0;
    s->direct = !swap[0] || !swap[1];
    memory_region_transaction_begin();
    memory_region_set_alias_offset(&s->aper[1], s->aper1_base);
    memory_region_set_enabled(&s->swap_io[0], swap[0]);
    memory_region_set_enabled(&s->swap_io[1], swap[1]);
    memory_region_transaction_commit();
    if (was_direct && !s->direct) {
        ati_r300_harvest(s);            /* nobody else will from now on */
    }
}

/* ---- interrupts, cursor: everything that takes the BQL ---- */

static void update_irq(ATIR300State *s)
{
    uint32_t pending = qatomic_read(&s->int_status) &
                       qatomic_read(&s->r3.regs[R_GEN_INT_CNTL / 4]);

    pci_set_irq(PCI_DEVICE(s), pending != 0);
}

static void raise_interrupt(ATIR300State *s, uint32_t bits)
{
    qatomic_or(&s->int_status, bits);
    qatomic_or(&s->bql_work, WORK_IRQ);
}

/* Nanoseconds since the beam was last in the top left corner. */
static int64_t beam_ns(void)
{
    return qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) % VBLANK_PERIOD_NS;
}

static void vblank_arm(ATIR300State *s)
{
    if (r300_reg(&s->r3, R_GEN_INT_CNTL) &
        (INT_CRTC_VBLANK | INT_CRTC2_VBLANK)) {
        timer_mod(s->vblank, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                             VBLANK_PERIOD_NS - beam_ns());
    } else {
        timer_del(s->vblank);
    }
}

static void vblank_timer(void *opaque)
{
    ATIR300State *s = opaque;

    qatomic_or(&s->int_status, INT_CRTC_VBLANK | INT_CRTC2_VBLANK);
    update_irq(s);
    vblank_arm(s);
}

static void define_cursor(ATIR300State *s)
{
    uint32_t off = (r300_reg(&s->r3, R_CUR_OFFSET) & ~CUR_LOCK) +
                   r300_reg(&s->r3, R_DISPLAY_BASE_ADDR);
    uint32_t mode = r300_reg(&s->r3, R_CRTC_GEN_CNTL) >> CRTC_CUR_MODE_SHIFT;
    const int size = ATI_R300_CURSOR_SIZE;
    uint32_t voff, avail;
    QEMUCursor *c;

    if ((mode & 7) != 2 || !ati_r300_to_vram(s, off, &voff, &avail) ||
        avail < size * size * 4) {
        return;                         /* only 64x64 ARGB is supported */
    }
    c = cursor_alloc(size, size);
    for (int i = 0; i < size * size; i++) {
        c->data[i] = ldl_le_p(s->vram_ptr + voff + 4 * i);
    }
    qemu_console_set_cursor(s->con, c);
    cursor_unref(c);
}

static void move_cursor(ATIR300State *s)
{
    uint32_t posn = r300_reg(&s->r3, R_CUR_HORZ_VERT_POSN);
    uint32_t off = r300_reg(&s->r3, R_CUR_HORZ_VERT_OFF);
    bool on = r300_reg(&s->r3, R_CRTC_GEN_CNTL) & CRTC_CUR_EN;

    /* at the top and left edges the image is cut instead */
    qemu_console_set_mouse(s->con,
                           (int)((posn >> 16) & 0x3fff) - (int)((off >> 16) & 0x3f),
                           (int)(posn & 0xfff) - (int)(off & 0x3f), on);
}

/* The cursor of the display driver for QEMU's VGA. */
static void ndrv_cursor(ATIR300State *s, bool define)
{
    ATIR300Vbe *v = &s->vbe;
    uint32_t w = v->cur_size & 0xffff, h = v->cur_size >> 16;
    int hot_x = v->cur_hot & 0xffff, hot_y = v->cur_hot >> 16;

    if (!w || !h) {
        return;
    }
    hot_x = MIN(hot_x, w - 1);
    hot_y = MIN(hot_y, h - 1);
    if (define) {
        QEMUCursor *c = cursor_alloc(w, h);

        c->hot_x = hot_x;
        c->hot_y = hot_y;
        memcpy(c->data, v->cur_pixels, w * h * 4);
        qemu_console_set_cursor(s->con, c);
        cursor_unref(c);
    }
    qemu_console_set_mouse(s->con, v->cur_x + hot_x, v->cur_y + hot_y,
                           v->cur_show & 1);
}

static void do_bql_work(ATIR300State *s)
{
    unsigned work = qatomic_xchg(&s->bql_work, 0);

    if (work & WORK_IRQ) {
        update_irq(s);
    }
    if (work & WORK_VBLANK) {
        vblank_arm(s);
    }
    if (work & WORK_HARVEST) {
        ati_r300_harvest(s);
        qemu_event_set(&s->harvested);
    }
    if (work & (WORK_APERTURES | WORK_CURSOR | WORK_CURSOR_MOVE)) {
        ati_r300_lock(s);
        if (work & WORK_APERTURES) {
            update_apertures(s);
        }
        if (s->vbe.cur_size) {
            ndrv_cursor(s, work & WORK_CURSOR);
        } else {
            if (work & WORK_CURSOR) {
                define_cursor(s);
            }
            if (work & (WORK_CURSOR | WORK_CURSOR_MOVE)) {
                move_cursor(s);
            }
        }
        ati_r300_unlock(s);
    }
}

static void bql_work_bh(void *opaque)
{
    do_bql_work(opaque);
}

/* ---- registers ---- */

static uint32_t ddc_read(ATIR300State *s, uint32_t val)
{
    /* released lines float high; the monitor may hold SDA down */
    uint32_t en = val >> 16, y = (val & en) | ~en;

    if (!s->ddc_sda) {
        y &= ~1u;
    }
    return (val & ~0xf00u) | (y & 0xf) << 8;
}

static void ddc_write(ATIR300State *s, uint32_t val)
{
    uint32_t level = (val & (val >> 16)) | ~(val >> 16);

    bitbang_i2c_set(&s->ddc, BITBANG_I2C_SCL, (level >> 1) & 1);
    s->ddc_sda = bitbang_i2c_set(&s->ddc, BITBANG_I2C_SDA, level & 1);
}

static uint32_t reg_read(ATIR300State *s, uint32_t reg)
{
    PCIDevice *pci = PCI_DEVICE(s);
    uint32_t val = r300_reg(&s->r3, reg), idx;

    switch (reg) {
    case R_MM_DATA:
        idx = r300_reg(&s->r3, R_MM_INDEX);
        if (idx & MM_APER) {
            idx &= ~MM_APER & ~3u;
            return idx < s->vram_size ? ldl_le_p(s->vram_ptr + idx) : 0;
        }
        idx &= 0x7ffc;
        return idx > R_MM_DATA && idx < R300_REG_SPACE ? reg_read(s, idx) : 0;
    case R_CLOCK_CNTL_DATA:
        idx = r300_reg(&s->r3, R_CLOCK_CNTL_INDEX) & PLL_ADDR_MASK;
        /* updates of the PLL dividers are never pending */
        return s->pll[idx] & (idx == PLL_PPLL_REF_DIV ||
                              idx == PLL_P2PLL_REF_DIV ? ~0x8000u : ~0u);
    case R_CRTC_STATUS:
    case R_CRTC2_STATUS:
        return beam_ns() >= VBLANK_PERIOD_NS / 20 * 19 ?
               CRTC_VBLANK_CUR | CRTC_VBLANK_SAVE : 0;
    case R_CRTC_VLINE_CRNT_VLINE:
    case R_CRTC2_VLINE_CRNT_VLINE:
        idx = (r300_reg(&s->r3, R_CRTC_V_TOTAL_DISP) & 0xfff) + 1;
        return (val & 0x7ff) | (beam_ns() * idx / VBLANK_PERIOD_NS) << 16;
    case R_CRTC_CRNT_FRAME:
    case R_CRTC2_CRNT_FRAME:
        return qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / VBLANK_PERIOD_NS &
               0x1fffff;
    case R_GPIO_DVI_DDC:
        return ddc_read(s, val);
    case R_GPIO_VGA_DDC:
    case R_GPIO_MONID:
    case R_GPIO_CRT2_DDC:
        /* nothing attached: lines that are not driven are high */
        return (val & ~0xf00u) | (((val & (val >> 16)) | ~(val >> 16)) & 0xf) << 8;
    case R_PALETTE_INDEX:
        return s->palette_wr | s->palette_rd << 16;
    case R_PALETTE_DATA:
        val = s->palette[s->palette_rd];
        s->palette_rd = (s->palette_rd + 1) & 0xff;
        return val;
    case R_CONFIG_MEMSIZE:
        return s->vram_size - HIDDEN_VRAM;
    case R_CONFIG_APER_0_BASE:
        return pci_get_long(pci->config + PCI_BASE_ADDRESS_0) & ~0xfu;
    case R_CONFIG_APER_1_BASE:
        return (pci_get_long(pci->config + PCI_BASE_ADDRESS_0) & ~0xfu) +
               s->aper_size;
    case R_CONFIG_APER_SIZE:
        return s->aper_size;
    case R_CONFIG_REG_1_BASE:
        return pci_get_long(pci->config + PCI_BASE_ADDRESS_2) & ~0xfu;
    case R_CONFIG_REG_APER_SIZE:
        return ATI_R300_MMIO_SIZE;
    case R_CONFIG_MIRROR ... R_CONFIG_MIRROR + 0xfc:
        return pci_get_long(pci->config + (reg - R_CONFIG_MIRROR));
    case R_MC_STATUS:
        return R300_MC_IDLE | RADEON_MC_IDLE;
    case R_MC_IND_DATA:
        return s->mc_ind[r300_reg(&s->r3, R_MC_IND_INDEX) & 0xff];
    case R_CP_ME_RAM_DATAH:
        return s->cp_ucode[s->cp_ucode_raddr][0];
    case R_CP_ME_RAM_DATAL:
        val = s->cp_ucode[s->cp_ucode_raddr][1];
        s->cp_ucode_raddr = (s->cp_ucode_raddr + 1) & 0xff;
        return val;
    case R_CP_STAT:
    case R_CP_CSQ_STAT:
    case R_CP_CSQ2_STAT:
        return 0;
    case R_DSTCACHE_CTLSTAT:
    case R_RB2D_DSTCACHE_CTLSTAT:
    case R_RB3D_DSTCACHE_CTLSTAT:
    case R_ZB_ZCACHE_CTLSTAT:
        return val & ~(1u << 31);       /* a flush is done at once */
    default:
        ati_r300_2d_reg_read(s, reg, &val);
        return val;
    }
}

static void soft_reset(ATIR300State *s)
{
    ati_r300_finish(s);
    ati_r300_cp_reset(s);
}

/* With the lock; also for writes from the command stream. */
void ati_r300_reg_write(ATIR300State *s, uint32_t reg, uint32_t val)
{
    uint32_t *r, old, idx;

    if (reg >= R300_REG_SPACE) {
        qemu_log_mask(LOG_UNIMP, "ati-r300: write to register 0x%04x\n", reg);
        return;
    }
    if (reg >= R_CP_CSQ_APER && reg <= R_CP_CSQ_APER_END) {
        if (!s->cp_in_packet) {
            ati_r300_cp_pio(s, val);
        }
        return;
    }
    if (ati_r300_2d_reg_write(s, reg, val)) {
        return;
    }
    r = &s->r3.regs[reg / 4];
    old = *r;
    if (reg >= R_SCRATCH_REG0 && reg <= R_SCRATCH_REG5) {
        /*
         * What was drawn before has to be there when the driver sees the new
         * value, which it can read without the lock.
         */
        ati_r300_finish(s);
        qatomic_store_release(r, val);
    } else if (reg >= 0x1c90) {
        r300_state_write(&s->r3, reg, val);
    } else {
        qatomic_set(r, val);
    }

    switch (reg) {
    case R_MM_DATA:
        idx = r300_reg(&s->r3, R_MM_INDEX);
        if (idx & MM_APER) {
            idx &= ~MM_APER & ~3u;
            if (idx < s->vram_size) {
                stl_le_p(s->vram_ptr + idx, val);
                ati_r300_vram_written(s, idx, 4);
            }
        } else if ((idx & 0x7ffc) > R_MM_DATA) {
            ati_r300_reg_write(s, idx & 0x7ffc, val);
        }
        break;
    case R_CLOCK_CNTL_DATA:
        idx = r300_reg(&s->r3, R_CLOCK_CNTL_INDEX);
        if (idx & PLL_WR_EN) {
            s->pll[idx & PLL_ADDR_MASK] = val;
        }
        break;
    case R_GEN_INT_CNTL:
        qatomic_or(&s->bql_work, WORK_IRQ | WORK_VBLANK);
        break;
    case R_GEN_INT_STATUS:
        qatomic_and(&s->int_status, ~val);
        if (val & INT_SW_FIRE) {
            ati_r300_finish(s);
            raise_interrupt(s, INT_SW);
        }
        qatomic_or(&s->bql_work, WORK_IRQ);
        break;
    case R_CRTC_GEN_CNTL:
        qatomic_set(&s->full_update, true);
        if ((old ^ val) & (CRTC_CUR_EN | 7 << CRTC_CUR_MODE_SHIFT)) {
            qatomic_or(&s->bql_work, WORK_CURSOR);
        }
        break;
    case R_CRTC_EXT_CNTL:
    case R_CRTC_H_TOTAL_DISP:
    case R_CRTC_V_TOTAL_DISP:
    case R_CRTC_OFFSET:
    case R_CRTC_PITCH:
    case R_DISPLAY_BASE_ADDR:
        qatomic_set(&s->full_update, true);
        break;
    case R_CUR_OFFSET:
        /* the lock bit is shared by the three registers */
        if (!(val & CUR_LOCK)) {
            qatomic_or(&s->bql_work, WORK_CURSOR);
        }
        break;
    case R_CUR_HORZ_VERT_POSN:
        if (!(val & CUR_LOCK)) {
            qatomic_or(&s->bql_work, WORK_CURSOR_MOVE);
        }
        break;
    case R_GPIO_DVI_DDC:
        ddc_write(s, val);
        break;
    case R_PALETTE_INDEX:
        s->palette_wr = val & 0xff;
        s->palette_rd = (val >> 16) & 0xff;
        break;
    case R_PALETTE_30_DATA:
        val = (val >> 6 & 0xff0000) | (val >> 4 & 0xff00) | (val >> 2 & 0xff);
        /* fall through */
    case R_PALETTE_DATA:
        s->palette[s->palette_wr] = val & 0xffffff;
        s->palette_wr = (s->palette_wr + 1) & 0xff;
        qatomic_set(&s->full_update, true);
        break;
    case R_RBBM_SOFT_RESET:
        if (val & SOFT_RESET_CP) {
            soft_reset(s);
        }
        break;
    case R_HOST_PATH_CNTL:
    case R_SURFACE_CNTL ... R_SURFACE0_INFO + 7 * SURFACE_STRIDE:
        if (old != val) {
            qatomic_or(&s->bql_work, WORK_APERTURES);
        }
        break;
    case R_MC_IND_DATA:
        s->mc_ind[r300_reg(&s->r3, R_MC_IND_INDEX) & 0xff] = val;
        break;
    case R_CP_RB_CNTL:
    case R_CP_RB_BASE:
        s->cp_fetch.count = 0;
        break;
    case R_CP_RB_RPTR_WR:
        if (r300_reg(&s->r3, R_CP_RB_CNTL) & RB_RPTR_WR_ENA) {
            qatomic_set(&s->cp_rptr, val & 0x7fffff);
        }
        break;
    case R_CP_RB_WPTR:
        if (!s->cp_in_packet) {
            qatomic_set(&s->cp_wptr, val & 0x7fffff);
            ati_r300_cp_kick(s);
        }
        break;
    case R_CP_DMA_CMD:
        ati_r300_cp_dma(s);
        break;
    case R_CP_IB_BUFSZ:
        ati_r300_cp_start_ib(s, r300_reg(&s->r3, R_CP_IB_BASE), val);
        break;
    case R_CP_ME_RAM_ADDR:
        s->cp_ucode_waddr = val & 0xff;
        break;
    case R_CP_ME_RAM_RADDR:
        s->cp_ucode_raddr = val & 0xff;
        break;
    case R_CP_ME_RAM_DATAH:
        s->cp_ucode[s->cp_ucode_waddr][0] = val;
        break;
    case R_CP_ME_RAM_DATAL:
        s->cp_ucode[s->cp_ucode_waddr][1] = val;
        s->cp_ucode_waddr = (s->cp_ucode_waddr + 1) & 0xff;
        break;
    case R_SCRATCH_REG0 ... R_SCRATCH_REG5:
        ati_r300_cp_scratch(s, (reg - R_SCRATCH_REG0) / 4);
        break;
    case R_TX_INVALTAGS:
        s->harvest = true;
        break;
    case R_ZB_ZPASS_DATA:
        ati_r300_zpass_start(s, val);
        break;
    case R_ZB_ZPASS_ADDR:
        ati_r300_zpass_store(s, val);
        break;
    }
}

/* ---- the registers of QEMU's VGA ---- */

#define NDRV_EDID           0x0000
#define NDRV_VGA_PORTS      0x0400      /* 0x3c0 and up */
#define NDRV_DISPI          0x0500
#define NDRV_CURSOR         0xff00
#define NDRV_END            0xff20

/* Program the CRTC from the DISPI registers. */
static void ndrv_set_mode(ATIR300State *s)
{
    const uint16_t *v = s->vbe.index;
    unsigned bpp = v[VBE_DISPI_INDEX_BPP];
    unsigned bytes = bpp == 8 ? 1 : bpp == 32 ? 4 : 2;
    uint32_t w = v[VBE_DISPI_INDEX_XRES], h = v[VBE_DISPI_INDEX_YRES];
    uint32_t pitch = MAX(v[VBE_DISPI_INDEX_VIRT_WIDTH], w);
    static const uint8_t width_code[] = { [1] = 2, [2] = 3, [4] = 6 };
    /* the byte swap a display driver sets up for pixels of that size */
    static const uint8_t swap[] = { [1] = 0, [2] = 1, [4] = 2 };
    uint32_t cntl = CRTC_EN | CRTC_EXT_DISP_EN |
                    width_code[bytes] << CRTC_PIX_WIDTH_SHIFT;

    if (!(v[VBE_DISPI_INDEX_ENABLE] & VBE_DISPI_ENABLED) || w < 8 || !h) {
        cntl &= ~CRTC_EN;
    }
    ati_r300_reg_write(s, R_CRTC_H_TOTAL_DISP,
                       (w / 8 - 1) << 16 | (w / 8 + 31));
    ati_r300_reg_write(s, R_CRTC_V_TOTAL_DISP, (h - 1) << 16 | (h + 27));
    ati_r300_reg_write(s, R_CRTC_PITCH, pitch / 8);
    ati_r300_reg_write(s, R_CRTC_OFFSET,
                       (v[VBE_DISPI_INDEX_Y_OFFSET] * pitch +
                        v[VBE_DISPI_INDEX_X_OFFSET]) * bytes);
    if (target_big_endian()) {
        ati_r300_reg_write(s, R_SURFACE_CNTL,
                           swap[bytes] << SURF_AP0_SWP_SHIFT |
                           swap[bytes] << SURF_AP1_SWP_SHIFT);
    }
    ati_r300_reg_write(s, R_CRTC_GEN_CNTL, cntl);
}

static bool ndrv_read(ATIR300State *s, uint32_t addr, unsigned size,
                      uint32_t *val)
{
    ATIR300Vbe *v = &s->vbe;

    if (size == 1 && addr < 128 && !v->mode_set) {
        *val = s->edid->edid_blob[addr];
        return true;
    }
    if (size == 2 && addr >= NDRV_DISPI &&
        addr < NDRV_DISPI + 2 * VBE_DISPI_INDEX_NB) {
        *val = v->index[(addr - NDRV_DISPI) / 2];
        return true;
    }
    if (size == 1 && addr == NDRV_VGA_PORTS + 9) {
        *val = s->palette[v->dac_read] >> (16 - 8 * v->dac_sub) & 0xff;
        if (++v->dac_sub == 3) {
            v->dac_sub = 0;
            v->dac_read++;
        }
        return true;
    }
    if (addr >= NDRV_CURSOR && addr < NDRV_END) {
        *val = addr == NDRV_CURSOR + 0x18 ? 0x48574331 /* 'HWC1' */ : 0;
        return true;
    }
    return false;
}

/*
 * The cursor registers: 00 width and height << 16, which starts an upload;
 * 04 the next ARGB pixel; 08 upload complete; 0c, 10 position of the image;
 * 14 visible; 18 reads "HWC1"; 1c the hot spot, x and y << 16.
 */
static bool ndrv_write(ATIR300State *s, uint32_t addr, uint32_t val,
                       unsigned size)
{
    ATIR300Vbe *v = &s->vbe;
    unsigned i;

    if (size == 2 && addr >= NDRV_DISPI &&
        addr < NDRV_DISPI + 2 * VBE_DISPI_INDEX_NB) {
        i = (addr - NDRV_DISPI) / 2;
        if (i == VBE_DISPI_INDEX_ID || i == VBE_DISPI_INDEX_VIDEO_MEMORY_64K) {
            return true;
        }
        v->index[i] = val;
        if (i == VBE_DISPI_INDEX_XRES) {
            v->index[VBE_DISPI_INDEX_VIRT_WIDTH] = val;
        }
        if (i >= VBE_DISPI_INDEX_ENABLE) {
            v->mode_set = true;
            ndrv_set_mode(s);
        }
        return true;
    }
    if (size == 1 && addr >= NDRV_VGA_PORTS && addr < NDRV_VGA_PORTS + 0x20) {
        switch (addr - NDRV_VGA_PORTS) {
        case 7:
            v->dac_read = val;
            v->dac_sub = 0;
            break;
        case 8:
            v->dac_write = val;
            v->dac_sub = 0;
            break;
        case 9:
            v->dac_latch[v->dac_sub] = val;
            if (++v->dac_sub == 3) {
                v->dac_sub = 0;
                s->palette[v->dac_write++] = v->dac_latch[0] << 16 |
                                             v->dac_latch[1] << 8 |
                                             v->dac_latch[2];
                qatomic_set(&s->full_update, true);
            }
            break;
        }
        return true;
    }
    if (addr < NDRV_CURSOR || addr >= NDRV_END) {
        return false;
    }
    switch (addr - NDRV_CURSOR) {
    case 0x00:
        v->cur_size = MIN(val & 0xffff, ATI_R300_CURSOR_SIZE) |
                      MIN(val >> 16, ATI_R300_CURSOR_SIZE) << 16;
        v->cur_count = 0;
        break;
    case 0x04:
        if (v->cur_count < ARRAY_SIZE(v->cur_pixels)) {
            v->cur_pixels[v->cur_count++] = val;
        }
        break;
    case 0x08:
        qatomic_or(&s->bql_work, WORK_CURSOR);
        break;
    case 0x0c:
        v->cur_x = (int16_t)val;
        break;
    case 0x10:
        v->cur_y = (int16_t)val;
        break;
    case 0x14:
        v->cur_show = val;
        qatomic_or(&s->bql_work, WORK_CURSOR_MOVE);
        break;
    case 0x1c:
        v->cur_hot = val;
        break;
    }
    return true;
}

/* ---- register BAR; called without the BQL ---- */

/* Registers that drivers poll: do not make them wait for the lock. */
static bool poll_read(ATIR300State *s, uint32_t reg, uint32_t *val)
{
    switch (reg) {
    case R_RBBM_STATUS:
    case R_GUI_STAT:
        *val = RBBM_FIFO_FREE;
        if (qatomic_read(&s->cp_running) ||
            qatomic_read(&s->cp_wptr) != qatomic_read(&s->cp_rptr)) {
            *val |= RBBM_GUI_ACTIVE | RBBM_CP_CMDSTRM_BUSY;
        }
        return true;
    case R_CP_RB_RPTR:
        *val = qatomic_read(&s->cp_rptr);
        return true;
    case R_CP_RB_WPTR:
        *val = qatomic_read(&s->cp_wptr);
        return true;
    case R_GEN_INT_STATUS:
        *val = qatomic_read(&s->int_status);
        return true;
    case R_SCRATCH_REG0 ... R_SCRATCH_REG5:
        *val = qatomic_load_acquire(&s->r3.regs[reg / 4]);
        return true;
    default:
        return false;
    }
}

static uint64_t mmio_read(void *opaque, hwaddr addr, unsigned size)
{
    ATIR300State *s = opaque;
    uint32_t reg = addr & ~3u, val;

    /* smaller accesses may be meant for the EDID */
    if (size != 4 || !poll_read(s, reg, &val)) {
        ati_r300_lock(s);
        if (ndrv_read(s, addr, size, &val)) {
            ati_r300_unlock(s);
            return val;
        }
        if (!poll_read(s, reg, &val)) {
            val = reg < R300_REG_SPACE ? reg_read(s, reg) : 0;
        }
        ati_r300_unlock(s);
    }
    trace_ati_r300_mmio_read(addr, size, val);
    return extract32(val, (addr & 3) * 8, size * 8);
}

static void mmio_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    ATIR300State *s = opaque;
    uint32_t reg = addr & ~3u;

    trace_ati_r300_mmio_write(addr, size, val);
    if (addr == R_CP_RB_WPTR && size == 4) {
        qatomic_set(&s->cp_wptr, val & 0x7fffff);
        ati_r300_cp_kick(s);
        return;
    }
    ati_r300_lock(s);
    s->budget = ATI_R300_PACKET_PIXELS;
    if (!ndrv_write(s, addr, val, size)) {
        if (size < 4) {
            /* bytes written as 0 to an acknowledge register do nothing */
            uint32_t old = reg == R_GEN_INT_STATUS || reg >= R300_REG_SPACE ?
                           0 : r300_reg(&s->r3, reg);

            val = deposit32(old, (addr & 3) * 8, size * 8, val);
        }
        ati_r300_reg_write(s, reg, val);
    }
    ati_r300_unlock(s);

    if (qatomic_read(&s->bql_work)) {
        bool locked = bql_locked();

        if (!locked) {
            bql_lock();
        }
        do_bql_work(s);
        if (!locked) {
            bql_unlock();
        }
    }
}

static const MemoryRegionOps mmio_ops = {
    .read = mmio_read,
    .write = mmio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/* ---- display ---- */

static bool get_mode(ATIR300State *s, typeof(s->mode) *m)
{
    uint32_t gen = qatomic_read(&s->r3.regs[R_CRTC_GEN_CNTL / 4]);
    uint32_t h = qatomic_read(&s->r3.regs[R_CRTC_H_TOTAL_DISP / 4]);
    uint32_t v = qatomic_read(&s->r3.regs[R_CRTC_V_TOTAL_DISP / 4]);
    uint32_t base = qatomic_read(&s->r3.regs[R_DISPLAY_BASE_ADDR / 4]);
    uint32_t fb = qatomic_read(&s->r3.regs[R_MC_FB_LOCATION / 4]) << 16;
    uint32_t bytes;

    memset(m, 0, sizeof(*m));
    m->width = (((h >> 16) & 0x1ff) + 1) * 8;
    m->height = ((v >> 16) & 0xfff) + 1;
    switch ((gen >> CRTC_PIX_WIDTH_SHIFT) & 0xf) {
    case 2:
        m->bpp = 8;
        break;
    case 3:
        m->bpp = 15;
        break;
    case 4:
        m->bpp = 16;
        break;
    case 6:
        m->bpp = 32;
        break;
    default:
        return false;
    }
    bytes = (m->bpp + 1) / 8;
    m->pitch = (qatomic_read(&s->r3.regs[R_CRTC_PITCH / 4]) & 0x7ff) * 8 *
               bytes;
    m->off = qatomic_read(&s->r3.regs[R_CRTC_OFFSET / 4]) & CRTC_OFFSET_MASK;
    if (base >= fb && base - fb < s->vram_size) {
        m->off += base - fb;
    }
    return (gen & (CRTC_EN | CRTC_DISP_REQ_EN_B)) == CRTC_EN &&
           !(qatomic_read(&s->r3.regs[R_CRTC_EXT_CNTL / 4]) & CRTC_DISPLAY_DIS) &&
           m->width >= 64 && m->height >= 64 &&
           m->pitch >= m->width * bytes &&
           (uint64_t)m->off + (uint64_t)m->pitch * m->height <= s->vram_size;
}

static bool set_scanout_texture(ATIR300State *s)
{
    ScanoutTextureNative native = { .type = SCANOUT_TEXTURE_NATIVE_TYPE_METAL };

    if (s->mode.bpp != 32 || !s->ops->scanout_texture ||
        !qemu_console_has_gl(s->con)) {
        return false;
    }
    /* NULL if the display does not draw with Metal, or on another GPU */
    native.handle = s->ops->scanout_texture(s->renderer,
                                            qemu_egl_angle_native_device,
                                            s->mode.off,
                                            s->mode.pitch, s->mode.width,
                                            s->mode.height);
    if (!native.handle) {
        return false;
    }
    qemu_console_gl_scanout_texture(s->con, 0, true, s->mode.width,
                                    s->mode.height, 0, 0, s->mode.width,
                                    s->mode.height, native, NULL);
    return true;
}

static void set_mode(ATIR300State *s)
{
    static const struct {
        uint8_t bpp;
        pixman_format_code_t format;
    } formats[] = {
        { 32, PIXMAN_LE_x8r8g8b8 },
#if !HOST_BIG_ENDIAN
        { 16, PIXMAN_r5g6b5 },
        { 15, PIXMAN_x1r5g5b5 },
#endif
    };
    DisplaySurface *surface = NULL;

    trace_ati_r300_mode(s->mode.width, s->mode.height, s->mode.bpp,
                        s->mode.off, s->mode.pitch);
    if (s->native_scanout) {
        qemu_console_gl_scanout_disable(s->con);
    }
    /* video memory has the pixels the way the console wants them */
    for (int i = 0; i < ARRAY_SIZE(formats); i++) {
        if (s->mode.bpp == formats[i].bpp) {
            surface = qemu_create_displaysurface_from(s->mode.width,
                                                      s->mode.height,
                                                      formats[i].format,
                                                      s->mode.pitch,
                                                      s->vram_ptr + s->mode.off);
        }
    }
    if (!surface) {
        surface = qemu_create_displaysurface(s->mode.width, s->mode.height);
    }
    qemu_console_set_surface(s->con, surface);
    s->native_scanout = set_scanout_texture(s);
}

/* 8 bits per pixel go through the palette. */
static void draw_indexed(ATIR300State *s, uint32_t y0, uint32_t y1)
{
    DisplaySurface *surface = qemu_console_surface(s->con);

    for (uint32_t y = y0; y < y1; y++) {
        const uint8_t *src = s->vram_ptr + s->mode.off + y * s->mode.pitch;
        uint32_t *dst = (uint32_t *)((uint8_t *)surface_data(surface) +
                                     y * surface_stride(surface));

        for (uint32_t x = 0; x < s->mode.width; x++) {
            dst[x] = s->palette[src[x]];
        }
    }
}

static void show_rows(ATIR300State *s, uint32_t y0, uint32_t y1)
{
    if (s->mode.bpp == 8) {
        draw_indexed(s, y0, y1);
    }
    if (s->native_scanout) {
        qemu_console_gl_update(s->con, 0, y0, s->mode.width, y1 - y0);
    } else {
        qemu_console_update(s->con, 0, y0, s->mode.width, y1 - y0);
    }
}

static bool gfx_update(void *opaque)
{
    ATIR300State *s = opaque;
    typeof(s->mode) mode;
    uint32_t y0 = ~0u, y1 = 0;
    bool full;

    if (s->gl_block) {
        return true;
    }
    full = qatomic_xchg(&s->full_update, false);
    if (!get_mode(s, &mode)) {
        if (s->mode.width) {
            memset(&s->mode, 0, sizeof(s->mode));
            if (s->native_scanout) {
                qemu_console_gl_scanout_disable(s->con);
                s->native_scanout = false;
            }
            qemu_console_set_surface(s->con, NULL);
        }
        return true;
    }
    if (memcmp(&mode, &s->mode, sizeof(mode))) {
        s->mode = mode;
        set_mode(s);
        full = true;
    }
    ati_r300_harvest(s);
    for (uint32_t p = mode.off >> ATI_R300_PAGE_BITS;
         p <= (mode.off + mode.pitch * mode.height - 1) >> ATI_R300_PAGE_BITS;
         p++) {
        uint32_t start, end;

        if (!test_bit(p, s->disp_dirty)) {
            continue;
        }
        clear_bit_atomic(p, s->disp_dirty);
        start = p << ATI_R300_PAGE_BITS;
        end = start + ATI_R300_PAGE_SIZE - 1;
        start = start < mode.off ? 0 : (start - mode.off) / mode.pitch;
        end = MIN((end - mode.off) / mode.pitch + 1, mode.height);
        if (y1 && start > y1 + 16) {
            /* far below what has been collected: two updates */
            if (!full && !s->native_scanout) {
                show_rows(s, y0, y1);
                y0 = ~0u;
            }
        }
        y0 = MIN(y0, start);
        y1 = MAX(y1, end);
    }
    if (full) {
        show_rows(s, 0, mode.height);
    } else if (y1) {
        show_rows(s, y0, y1);
    }
    return true;
}

static void gfx_invalidate(void *opaque)
{
    ATIR300State *s = opaque;

    qatomic_set(&s->full_update, true);
}

static void gfx_gl_block(void *opaque, bool block)
{
    ATIR300State *s = opaque;

    s->gl_block += block ? 1 : -1;
}

static const GraphicHwOps gfx_ops = {
    .invalidate = gfx_invalidate,
    .gfx_update = gfx_update,
    .gl_block = gfx_gl_block,
};

/* ---- device ---- */

static void reset_registers(ATIR300State *s)
{
    uint32_t *r = s->r3.regs;
    uint32_t swap = target_big_endian() ? 2 : 0;
    uint16_t *v = s->vbe.index;

    memset(&s->r3, 0, sizeof(s->r3));
    memset(s->pll, 0, sizeof(s->pll));
    memset(&s->vbe, 0, sizeof(s->vbe));
    s->int_status = 0;
    for (int i = 0; i < 256; i++) {
        s->palette[i] = i * 0x010101;
    }

    /*
     * The state the card's firmware leaves. On a Mac that includes the byte
     * swappers, and drivers look here for how the apertures are set up.
     */
    r[R_SURFACE_CNTL / 4] = swap << SURF_AP0_SWP_SHIFT |
                            swap << SURF_AP1_SWP_SHIFT;
    r[R_HOST_PATH_CNTL / 4] = HDP_APER_CNTL;
    r[R_MEM_CNTL / 4] = 2;              /* 256 bits wide */
    r[R_MC_FB_LOCATION / 4] = (s->vram_size - 1) & 0xffff0000;
    r[R_DP_WRITE_MASK / 4] = ~0u;
    r[R_SC_CLIP_RULE / 4] = 0xffff;
    /* 325 MHz for the engine and 310 MHz for the memory, from 27 MHz */
    s->pll[PLL_PPLL_REF_DIV] = 12;
    s->pll[PLL_M_SPLL_REF_FB_DIV] = 12 | 69 << 8 | 72 << 16;
    s->pll[PLL_SCLK_CNTL] = 1;
    s->pll[PLL_MCLK_CNTL] = 1;
    ati_r300_2d_reset(s);

    /* the mode that -g asks for, which OpenBIOS expects to find */
    v[VBE_DISPI_INDEX_ID] = VBE_DISPI_ID5;
    v[VBE_DISPI_INDEX_XRES] = graphic_width ?: 800;
    v[VBE_DISPI_INDEX_YRES] = graphic_height ?: 600;
    v[VBE_DISPI_INDEX_BPP] = graphic_depth ?: 32;
    v[VBE_DISPI_INDEX_VIRT_WIDTH] = v[VBE_DISPI_INDEX_XRES];
    v[VBE_DISPI_INDEX_VIRT_HEIGHT] = v[VBE_DISPI_INDEX_YRES];
    v[VBE_DISPI_INDEX_VIDEO_MEMORY_64K] = s->vram_size >> 16;
    if (target_big_endian()) {
        v[VBE_DISPI_INDEX_ENABLE] = VBE_DISPI_ENABLED | VBE_DISPI_LFB_ENABLED;
        ndrv_set_mode(s);
    }
}

static void ati_r300_reset(DeviceState *dev)
{
    ATIR300State *s = ATI_R300(dev);

    ati_r300_lock(s);
    ati_r300_finish(s);
    ati_r300_cp_reset(s);
    reset_registers(s);
    update_apertures(s);
    ati_r300_unlock(s);
    /* the command processor may be waiting for this one */
    qatomic_and(&s->bql_work, WORK_HARVEST);
    qatomic_set(&s->full_update, true);
    timer_del(s->vblank);
    update_irq(s);
    qemu_console_set_mouse(s->con, 0, 0, false);
}

static void vm_state_change(void *opaque, bool running, RunState state)
{
    /* nothing may change guest memory while the machine is stopped */
    ati_r300_cp_pause(opaque, !running);
}

static bool create_renderer(ATIR300State *s, Error **errp)
{
    static const R300RendererOps *const all[] = {
#ifdef CONFIG_DARWIN
        &r300_metal_ops,
#endif
        &r300_soft_ops,
    };
    size_t size = s->vram_size + ATI_R300_SCRATCH_SIZE;
    Error *err = NULL;

    for (int i = 0; i < ARRAY_SIZE(all); i++) {
        if (s->renderer_name && strcmp(s->renderer_name, all[i]->name)) {
            continue;
        }
        error_free(err);
        err = NULL;
        s->ops = all[i];
        s->renderer = all[i]->create(s->vram_ptr, size, &err);
        if (s->renderer) {
            if (all[i] == &r300_soft_ops && !s->renderer_name) {
                warn_report("ati-r300: no supported GPU, drawing in software");
            }
            return true;
        }
        if (s->renderer_name) {
            break;
        }
    }
    if (!err) {
        error_setg(&err, "unknown renderer '%s'", s->renderer_name);
    }
    error_propagate(errp, err);
    return false;
}

#define NDRV_FILENAME "qemu_vga_r300.ndrv"

/*
 * The firmware of the Power Macs hands the boot driver for Mac OS to the guest.
 * The one for QEMU's VGA card has rows of just the width of the screen, but
 * ATI's accelerated drivers for this card take them to be a multiple of 256
 * bytes long. Replace it with one which does the same.
 */
static void provide_mac_os_driver(void)
{
    FWCfgState *fw_cfg = fw_cfg_find();
    g_autofree char *path = NULL;
    g_autoptr(GError) err = NULL;
    char *data;
    size_t size;

    if (!target_base_ppc() || !fw_cfg) {
        return;
    }
    path = qemu_find_file(QEMU_FILE_TYPE_BIOS, NDRV_FILENAME);
    if (!path) {
        warn_report("ati-radeon-9700: %s not found, Mac OS X will only work "
                    "with some resolutions", NDRV_FILENAME);
    } else if (!g_file_get_contents(path, &data, &size, &err)) {
        warn_report("ati-radeon-9700: %s", err->message);
    } else {
        g_free(fw_cfg_modify_file(fw_cfg, "ndrv/qemu_vga.ndrv", data, size));
    }
}

static void ati_r300_realize(PCIDevice *dev, Error **errp)
{
    ATIR300State *s = ATI_R300(dev);
    Object *obj = OBJECT(dev);
    I2CSlave *ddc;

    if (s->vram_mb < 64 || s->vram_mb > 256 || !is_power_of_2(s->vram_mb)) {
        error_setg(errp, "vgamem_mb must be 64, 128 or 256");
        return;
    }
    s->vram_size = s->vram_mb * MiB;
    s->aper_size = s->vram_size / 2;

    if (!memory_region_init_ram(&s->vram, obj, "ati-r300.vram",
                                s->vram_size + ATI_R300_SCRATCH_SIZE, errp)) {
        return;
    }
    s->vram_ptr = memory_region_get_ram_ptr(&s->vram);
    if (!create_renderer(s, errp)) {
        return;
    }
    memory_region_set_log(&s->vram, true, DIRTY_MEMORY_VGA);
    s->page_gen = g_new0(uint32_t, s->vram_size >> ATI_R300_PAGE_BITS);
    s->disp_dirty = bitmap_new(s->vram_size >> ATI_R300_PAGE_BITS);

    memory_region_init(&s->bar, obj, "ati-r300.bar0", s->vram_size);
    for (int a = 0; a < 2; a++) {
        g_autofree char *aper = g_strdup_printf("ati-r300.aperture%d", a);
        g_autofree char *swap = g_strdup_printf("ati-r300.swap%d", a);

        memory_region_init_alias(&s->aper[a], obj, aper, &s->vram,
                                 a * s->aper_size, s->aper_size);
        memory_region_add_subregion(&s->bar, a * s->aper_size, &s->aper[a]);
        memory_region_init_io(&s->swap_io[a], obj, &swap_ops[a], s, swap,
                              s->aper_size);
        memory_region_enable_lockless_io(&s->swap_io[a]);
        memory_region_set_enabled(&s->swap_io[a], false);
        memory_region_add_subregion_overlap(&s->bar, a * s->aper_size,
                                            &s->swap_io[a], 1);
    }
    memory_region_init_io(&s->mmio, obj, &mmio_ops, s, "ati-r300.mmio",
                          ATI_R300_MMIO_SIZE);
    memory_region_enable_lockless_io(&s->mmio);
    memory_region_init_alias(&s->io, obj, "ati-r300.io", &s->mmio, 0, 256);
    pci_register_bar(dev, 0, PCI_BASE_ADDRESS_MEM_PREFETCH, &s->bar);
    pci_register_bar(dev, 1, PCI_BASE_ADDRESS_SPACE_IO, &s->io);
    pci_register_bar(dev, 2, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->mmio);
    dev->config[PCI_INTERRUPT_PIN] = 1;

    if (s->agp) {
        /*
         * Mac OS X drives the card only behind an AGP bridge. The status is
         * what the card can do: 2x and 4x with sideband addressing.
         */
        int cap = pci_add_capability(dev, PCI_CAP_ID_AGP, 0x58, PCI_AGP_SIZEOF,
                                     errp);
        if (cap < 0) {
            return;
        }
        dev->config[cap + PCI_AGP_VERSION] = 0x20;
        pci_set_long(dev->config + cap + PCI_AGP_STATUS,
                     0x1f000000 | PCI_AGP_STATUS_SBA | PCI_AGP_STATUS_RATE4 |
                     PCI_AGP_STATUS_RATE2 | PCI_AGP_STATUS_RATE1);
        pci_set_long(dev->wmask + cap + PCI_AGP_COMMAND, 0xffffffff);
    }
    if (pci_add_capability(dev, PCI_CAP_ID_PM, 0x50, PCI_PM_SIZEOF,
                           errp) < 0) {
        return;
    }
    pci_set_word(dev->config + 0x50 + PCI_PM_PMC, 2);

    s->i2c_bus = i2c_init_bus(DEVICE(dev), "ddc");
    bitbang_i2c_init(&s->ddc, s->i2c_bus);
    s->ddc_sda = 1;
    /* the defaults were put into the EDID before xres and yres were set */
    qemu_edid_generate(s->edid->edid_blob, sizeof(s->edid->edid_blob),
                       &s->edid->edid_info);
    ddc = I2C_SLAVE(s->edid);
    i2c_slave_set_address(ddc, 0x50);
    if (!qdev_realize(DEVICE(ddc), BUS(s->i2c_bus), errp)) {
        return;
    }

    qemu_mutex_init(&s->lock);
    s->bh = qemu_bh_new_guarded(bql_work_bh, s,
                                &DEVICE(dev)->mem_reentrancy_guard);
    s->vblank = timer_new_ns(QEMU_CLOCK_VIRTUAL, vblank_timer, s);
    s->line[0] = g_malloc(ATI_R300_LINE_SIZE);
    s->line[1] = g_malloc(ATI_R300_LINE_SIZE);
    s->con = qemu_graphic_console_create(DEVICE(dev), 0, &gfx_ops, s);
    s->agp_bridge = agp_find_bridge(dev);
    s->cp_paused = !runstate_is_running();
    provide_mac_os_driver();
    ati_r300_cp_init(s);
    s->vmstate = qdev_add_vm_change_state_handler(DEVICE(dev), vm_state_change,
                                                  NULL, s);
}

static void ati_r300_exit(PCIDevice *dev)
{
    ATIR300State *s = ATI_R300(dev);

    qemu_del_vm_change_state_handler(s->vmstate);
    ati_r300_cp_exit(s);
    if (s->native_scanout) {
        qemu_console_gl_scanout_disable(s->con);
    }
    qemu_graphic_console_close(s->con);
    timer_free(s->vblank);
    qemu_bh_delete(s->bh);
    s->ops->destroy(s->renderer);
    qemu_mutex_destroy(&s->lock);
    g_free(s->page_gen);
    g_free(s->disp_dirty);
    g_free(s->line[0]);
    g_free(s->line[1]);
}

static int ati_r300_pre_save(void *opaque)
{
    ATIR300State *s = opaque;

    s->zpass_count = s->ops->zpass(s->renderer, 0);
    s->ops->zpass(s->renderer, s->zpass_count);
    return 0;
}

static bool pio_count_valid(void *opaque, int version_id)
{
    ATIR300State *s = opaque;

    return s->pio_count < ATI_R300_MAX_PACKET;
}

static int ati_r300_post_load(void *opaque, int version_id)
{
    ATIR300State *s = opaque;

    s->cp_fetch.count = 0;
    s->harvest = true;
    if (s->palette_wr > 255 || s->palette_rd > 255 ||
        s->cp_ucode_waddr > 255 || s->cp_ucode_raddr > 255 ||
        s->r3.pvs_comp > 3 ||
        s->vbe.dac_sub > 2 || s->vbe.cur_count > ARRAY_SIZE(s->vbe.cur_pixels) ||
        (s->vbe.cur_size & 0xffff) > ATI_R300_CURSOR_SIZE ||
        (s->vbe.cur_size >> 16) > ATI_R300_CURSOR_SIZE ||
        !ati_r300_2d_valid(s)) {
        return -EINVAL;
    }
    if (s->pio_count && s->pio_count >= ati_r300_packet_size(s->pio_packet[0])) {
        return -EINVAL;
    }
    ati_r300_vram_written(s, 0, s->vram_size);
    update_apertures(s);
    vblank_arm(s);
    qatomic_set(&s->full_update, true);
    qatomic_and(&s->bql_work, WORK_HARVEST);
    qatomic_or(&s->bql_work, WORK_CURSOR);
    s->ops->zpass(s->renderer, s->zpass_count);
    qemu_bh_schedule(s->bh);
    return 0;
}

static const VMStateDescription vmstate_vbe = {
    .name = "ati-radeon-9700/vbe",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT16_ARRAY(index, ATIR300Vbe, 16),
        VMSTATE_UINT8(dac_write, ATIR300Vbe),
        VMSTATE_UINT8(dac_read, ATIR300Vbe),
        VMSTATE_UINT8(dac_sub, ATIR300Vbe),
        VMSTATE_UINT8_ARRAY(dac_latch, ATIR300Vbe, 3),
        VMSTATE_BOOL(mode_set, ATIR300Vbe),
        VMSTATE_UINT32(cur_size, ATIR300Vbe),
        VMSTATE_UINT32(cur_hot, ATIR300Vbe),
        VMSTATE_UINT32(cur_count, ATIR300Vbe),
        VMSTATE_UINT32(cur_show, ATIR300Vbe),
        VMSTATE_INT32(cur_x, ATIR300Vbe),
        VMSTATE_INT32(cur_y, ATIR300Vbe),
        VMSTATE_UINT32_ARRAY(cur_pixels, ATIR300Vbe,
                             ATI_R300_CURSOR_SIZE * ATI_R300_CURSOR_SIZE),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_host = {
    .name = "ati-radeon-9700/host-data",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(active, ATIR300HostData),
        VMSTATE_UINT32(dst_off, ATIR300HostData),
        VMSTATE_UINT32(dst_pitch, ATIR300HostData),
        VMSTATE_UINT32(bpp, ATIR300HostData),
        VMSTATE_INT32(x, ATIR300HostData),
        VMSTATE_INT32(y, ATIR300HostData),
        VMSTATE_INT32(width, ATIR300HostData),
        VMSTATE_INT32(height, ATIR300HostData),
        VMSTATE_INT32(col, ATIR300HostData),
        VMSTATE_INT32(row, ATIR300HostData),
        VMSTATE_INT32_ARRAY(clip, ATIR300HostData, 4),
        VMSTATE_UINT32(gmc, ATIR300HostData),
        VMSTATE_UINT32(fg, ATIR300HostData),
        VMSTATE_UINT32(bg, ATIR300HostData),
        VMSTATE_UINT32(write_mask, ATIR300HostData),
        VMSTATE_UINT32(swap, ATIR300HostData),
        VMSTATE_BOOL(big_endian, ATIR300HostData),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_2d = {
    .name = "ati-radeon-9700/2d",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(src_off, ATIR3002D),
        VMSTATE_UINT32(src_pitch, ATIR3002D),
        VMSTATE_UINT32(dst_off, ATIR3002D),
        VMSTATE_UINT32(dst_pitch, ATIR3002D),
        VMSTATE_UINT32(default_off, ATIR3002D),
        VMSTATE_UINT32(default_pitch, ATIR3002D),
        VMSTATE_UINT32(gmc, ATIR3002D),
        VMSTATE_INT32(src_x, ATIR3002D),
        VMSTATE_INT32(src_y, ATIR3002D),
        VMSTATE_INT32(dst_x, ATIR3002D),
        VMSTATE_INT32(dst_y, ATIR3002D),
        VMSTATE_UINT32(width, ATIR3002D),
        VMSTATE_UINT32(height, ATIR3002D),
        VMSTATE_BOOL(host_big_endian, ATIR3002D),
        VMSTATE_STRUCT(host, ATIR3002D, 1, vmstate_host, ATIR300HostData),
        VMSTATE_END_OF_LIST()
    }
};

/* The command processor is paused between two packets, nothing is pending. */
static const VMStateDescription vmstate_ati_r300 = {
    .name = "ati-radeon-9700",
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_save = ati_r300_pre_save,
    .post_load = ati_r300_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj, ATIR300State),
        VMSTATE_UINT32_ARRAY(r3.regs, ATIR300State, R300_REG_SPACE / 4),
        VMSTATE_UINT32_2DARRAY(r3.pvs, ATIR300State, R300_PVS_VECS, 4),
        VMSTATE_UINT32(r3.pvs_addr, ATIR300State),
        VMSTATE_UINT32(r3.pvs_comp, ATIR300State),
        VMSTATE_UINT32_ARRAY(pll, ATIR300State, 64),
        VMSTATE_UINT32_ARRAY(mc_ind, ATIR300State, 256),
        VMSTATE_UINT32_2DARRAY(cp_ucode, ATIR300State, 256, 2),
        VMSTATE_UINT32(cp_ucode_waddr, ATIR300State),
        VMSTATE_UINT32(cp_ucode_raddr, ATIR300State),
        VMSTATE_UINT32(int_status, ATIR300State),
        VMSTATE_UINT32_ARRAY(palette, ATIR300State, 256),
        VMSTATE_UINT32(palette_wr, ATIR300State),
        VMSTATE_UINT32(palette_rd, ATIR300State),
        VMSTATE_STRUCT(vbe, ATIR300State, 1, vmstate_vbe, ATIR300Vbe),
        VMSTATE_UINT32(cp_rptr, ATIR300State),
        VMSTATE_UINT32(cp_wptr, ATIR300State),
        VMSTATE_UINT32(cp_ib_addr, ATIR300State),
        VMSTATE_UINT32(cp_ib_left, ATIR300State),
        VMSTATE_UINT32(pio_count, ATIR300State),
        VMSTATE_VALIDATE("packet fits", pio_count_valid),
        VMSTATE_VARRAY_UINT32(pio_packet, ATIR300State, pio_count, 1,
                              vmstate_info_uint32, uint32_t),
        VMSTATE_STRUCT(d2, ATIR300State, 1, vmstate_2d, ATIR3002D),
        VMSTATE_UINT32(idx_vf, ATIR300State),
        VMSTATE_UINT32_ARRAY(idx_buffer, ATIR300State, 2),
        VMSTATE_BOOL(idx_buffer_valid, ATIR300State),
        VMSTATE_BOOL(zpass_active, ATIR300State),
        VMSTATE_UINT32(zpass_count, ATIR300State),
        VMSTATE_UINT32(zbuffer_off, ATIR300State),
        VMSTATE_UINT32(zbuffer_rows, ATIR300State),
        VMSTATE_END_OF_LIST()
    }
};

static const Property ati_r300_properties[] = {
    DEFINE_PROP_UINT32("vgamem_mb", ATIR300State, vram_mb, 128),
    DEFINE_PROP_STRING("renderer", ATIR300State, renderer_name),
    DEFINE_PROP_BOOL("agp", ATIR300State, agp, true),
};

static void ati_r300_init(Object *obj)
{
    ATIR300State *s = ATI_R300(obj);

    s->edid = I2CDDC(object_new(TYPE_I2CDDC));
    object_property_add_child(obj, "edid", OBJECT(s->edid));
    object_unref(OBJECT(s->edid));
    object_property_add_alias(obj, "xres", OBJECT(s->edid), "xres");
    object_property_add_alias(obj, "yres", OBJECT(s->edid), "yres");
}

static void ati_r300_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->vendor_id = PCI_VENDOR_ID_ATI;
    k->device_id = PCI_DEVICE_ID_ATI_R300_ND;
    k->subsystem_vendor_id = PCI_VENDOR_ID_ATI;
    k->subsystem_id = PCI_DEVICE_ID_ATI_R300_ND;
    k->class_id = PCI_CLASS_DISPLAY_VGA;
    k->realize = ati_r300_realize;
    k->exit = ati_r300_exit;
    dc->desc = "ATI Radeon 9700 PRO";
    dc->vmsd = &vmstate_ati_r300;
    dc->hotpluggable = false;
    device_class_set_legacy_reset(dc, ati_r300_reset);
    device_class_set_props(dc, ati_r300_properties);
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
}

static const TypeInfo ati_r300_info = {
    .name = TYPE_ATI_R300,
    .parent = TYPE_PCI_DEVICE,
    .instance_size = sizeof(ATIR300State),
    .instance_init = ati_r300_init,
    .class_init = ati_r300_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { INTERFACE_CONVENTIONAL_PCI_DEVICE },
        { },
    },
};

static void ati_r300_register_types(void)
{
    type_register_static(&ati_r300_info);
}

type_init(ati_r300_register_types)
